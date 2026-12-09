#!/usr/bin/env python3
"""Generate three large, structurally different synthetic FBX stress scenes.

Fallback big-model set for the fbxViewer renderer benchmarks, complementing
the real-world downloads in assets/models/external/big/. Each kind has a
distinct workload shape (the point is not repetition of the cube stress):

  city        Dense urban blocks. Three shared building geometries (body +
              proud window boxes merged into the geometry, facades on all
              four sides) instanced over a street grid. Few hundred instances,
              ~2.5M drawn triangles.
              Usage: python tools/gen_big_models_fbx.py city <out.fbx>
                     python tools/gen_big_models_fbx.py city <out.fbx> --blocks-x 10 --blocks-y 8

  terrain     Single-mesh heightfield "scan": analytic multi-octave relief
              with a carved basin, 1024x1024 vertices by default
              (~2.09M triangles, one geometry, one instance). This is the
              vertex-bound single-draw path: no instancing to hide behind.
              Usage: python tools/gen_big_models_fbx.py terrain <out.fbx> [--size 1024]

  mechanical  Industrial engine-rack assembly: torus housings, toothed
              gears, shafts, hex bolts, tapered blades and piston rods as
              shared geometries, instanced into a 20x20 engine farm
              (18,000 instances, ~1M drawn triangles).
              Usage: python tools/gen_big_models_fbx.py mechanical <out.fbx> [--units-x 20 --units-y 20]

All output follows the minimal ASCII FBX 7.3 subset that
tools/gen_test_fbx.py / gen_pipe_network_fbx.py proved ufbx reads natively:
shared Geometry records, one Model per placement (Lcl Translation, optional
Lcl Rotation about Z), OO connections Model->root and Geometry->Model.
Coordinates are x-east / y-north / z-up in the files themselves (the viewer
normalises axis conventions on import, as with the existing generators).
"""

import argparse
import math
from pathlib import Path

# --------------------------------------------------------------------------
# shared helpers
# --------------------------------------------------------------------------

def fmt_array(values, per_line=12):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append(",".join(f"{v:.6g}" for v in values[i:i + per_line]))
    return ",\n".join(lines)


def _enc_tri(faces, a, b, c):
    """Append one FBX triangle; the last index is encoded as ~c = -c-1."""
    faces.extend((a, b, -c - 1))


# Unit-cube topology from gen_test_fbx.py (verified outward winding).
# Corner order: 0(-,-,-) 1(+,-,-) 2(+,+,-) 3(-,+,-) 4(-,-,+) 5(+,-,+) 6(+,+,+) 7(-,+,+)
_CUBE_QUADS = (
    (0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4),
    (3, 7, 6, 2), (0, 4, 7, 3), (1, 2, 6, 5),
)


def append_box(verts, faces, cx, cy, cz, hx, hy, hz):
    """Append an axis-aligned box (8 verts, 6 quads) to verts/faces."""
    base = len(verts) // 3
    for sx, sy, sz in ((-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1),
                       (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)):
        verts.extend((cx + sx * hx, cy + sy * hy, cz + sz * hz))
    for q in _CUBE_QUADS:
        faces.extend((base + q[0], base + q[1], base + q[2], -(base + q[3]) - 1))


def prism(axis, length, radius, sides):
    """Closed prism along 'x' or 'z', centred on the origin.

    Same ring/cap construction as gen_pipe_network_fbx.py (outward winding,
    caps fanned from ring vertex 0). Returns (verts, encoded_faces).
    """
    ring = [(radius * math.cos(2 * math.pi * i / sides),
             radius * math.sin(2 * math.pi * i / sides)) for i in range(sides)]
    verts = []
    for off in (-length / 2.0, length / 2.0):
        for u, v in ring:
            if axis == "x":
                verts.extend((off, u, v))
            else:
                verts.extend((u, v, off))
    tris = []
    for i in range(sides):
        j = (i + 1) % sides
        tris.append((i, j, sides + j))
        tris.append((i, sides + j, sides + i))
    for i in range(1, sides - 1):
        tris.append((0, i + 1, i))
        tris.append((sides, sides + i, sides + i + 1))
    faces = []
    for a, b, c in tris:
        _enc_tri(faces, a, b, c)
    return verts, faces


def write_fbx(path, geoms, placements, creator):
    """Write the minimal ASCII FBX. geoms: [(name, verts, faces_encoded)];
    placements: [(geom_index0, x, y, z, rotz_deg)]."""
    count = len(placements)
    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "%s"\n}\n' % creator)
    parts.append("GlobalSettings:  {\n\tVersion: 1000\n")
    parts.append('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
    parts.append("Definitions:  {\n\tCount: %d\n" % (len(geoms) + 1))
    parts.append('\tObjectType: "Geometry" {\n\t\tCount: %d\n\t}\n' % len(geoms))
    parts.append('\tObjectType: "Model" {\n\t\tCount: %d\n\t}\n}\n' % count)
    parts.append("Objects:  {\n")
    for gid, (name, verts, faces) in enumerate(geoms):
        parts.append('\tGeometry: %d, "Geometry::%s", "Mesh" {\n' % (gid + 1, name))
        parts.append("\t\tVertices: *%d {\n\t\t\ta: %s\n\t\t}\n"
                     % (len(verts), fmt_array(verts)))
        parts.append("\t\tPolygonVertexIndex: *%d {\n\t\t\ta: %s\n\t\t}\n"
                     % (len(faces), fmt_array(faces)))
        parts.append("\t}\n")
    model_id_base = len(geoms) + 1
    for idx, (g, x, y, z, rotz) in enumerate(placements):
        parts.append('\tModel: %d, "Model::Part_%07d", "Mesh" {\n'
                     % (model_id_base + idx, idx))
        parts.append("\t\tVersion: 232\n")
        parts.append("\t\tProperties70:  {\n")
        parts.append('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",%g,%g,%g\n'
                     % (x, y, z))
        if rotz:
            parts.append('\t\t\tP: "Lcl Rotation", "Lcl Rotation", "", "A",0,0,%g\n' % rotz)
        parts.append("\t\t}\n\t}\n")
    parts.append("}\nConnections:  {\n")
    for idx, (g, x, y, z, rotz) in enumerate(placements):
        mid = model_id_base + idx
        parts.append('\tC: "OO",%d,0\n' % mid)
        parts.append('\tC: "OO",%d,%d\n' % (g + 1, mid))
    parts.append("}\n")
    out = Path(path)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("".join(parts), encoding="ascii")
    return out


# --------------------------------------------------------------------------
# city: multi-storey buildings with merged window boxes, street-grid blocks
# --------------------------------------------------------------------------

def building_geometry(w, d, h, cols_x, cols_y, rows):
    """Body box (z 0..h) plus proud window boxes on all four facades."""
    verts, faces = [], []
    append_box(verts, faces, 0, 0, h / 2.0, w / 2.0, d / 2.0, h / 2.0)
    # parapet rim
    append_box(verts, faces, 0, 0, h + 0.4, w / 2.0 + 0.3, d / 2.0 + 0.3, 0.4)
    win_w, win_h = 1.5, 1.7
    z0, z1 = 2.0, h - 1.5
    for r in range(rows):
        zc = z0 + (z1 - z0) * (r + 0.5) / rows
        for c in range(cols_x):                      # +/-y facades
            xc = -w / 2.0 + w * (c + 0.5) / cols_x
            append_box(verts, faces, xc, d / 2.0 + 0.07, zc, win_w / 2, 0.14, win_h / 2)
            append_box(verts, faces, xc, -d / 2.0 - 0.07, zc, win_w / 2, 0.14, win_h / 2)
        for c in range(cols_y):                      # +/-x facades
            yc = -d / 2.0 + d * (c + 0.5) / cols_y
            append_box(verts, faces, w / 2.0 + 0.07, yc, zc, 0.14, win_w / 2, win_h / 2)
            append_box(verts, faces, -w / 2.0 - 0.07, yc, zc, 0.14, win_w / 2, win_h / 2)
    # entrance block on +y facade
    append_box(verts, faces, 0, d / 2.0 + 0.5, 1.6, 2.2, 0.5, 1.6)
    return verts, faces


def gen_city(path, blocks_x, blocks_y):
    variants = [
        ("TowerA", building_geometry(24, 18, 45, 6, 4, 12)),
        ("TowerB", building_geometry(18, 14, 30, 5, 3, 8)),
        ("TowerC", building_geometry(30, 22, 70, 8, 6, 18)),
    ]
    geoms = [(name, v, f) for name, (v, f) in variants]
    placements = []
    block_w, block_d, street = 96.0, 84.0, 18.0
    # 3x3 buildings per block, jittered footprint slot, rotZ in 90-degree steps
    for by in range(blocks_y):
        for bx in range(blocks_x):
            ox = bx * (block_w + street)
            oy = by * (block_d + street)
            for gy in range(3):
                for gx in range(3):
                    gi = (bx * 3 + gx + by * 5 + gy * 7) % 3
                    x = ox + (gx + 0.5) * block_w / 3.0 + ((gx * 3 + gy) % 2 - 0.5) * 4.0
                    y = oy + (gy + 0.5) * block_d / 3.0
                    rotz = 90.0 * ((bx + gy + gx) % 4)
                    placements.append((gi, x, y, 0.0, rotz))
    out = write_fbx(path, geoms, placements, "fvmViewer big-city generator 1.0")
    tris = sum(len(f) // 3 for _, _, f in geoms)
    print("Generated %s: %d blocks (%dx%d), %d building instances over %d "
          "geometries (%d tris/geometry avg source), %.1f MB"
          % (out, blocks_x * blocks_y, blocks_x, blocks_y, len(placements),
             len(geoms), tris // max(len(geoms), 1), out.stat().st_size / 1e6))
    return out


# --------------------------------------------------------------------------
# terrain: single-mesh analytic heightfield scan (streamed write)
# --------------------------------------------------------------------------

def terrain_height(x, y):
    h = (18.0 * math.sin(x * 0.004 + 1.7) * math.cos(y * 0.0031)
         + 9.0 * math.sin(x * 0.013 + y * 0.007)
         + 4.5 * math.cos(x * 0.031) * math.sin(y * 0.027 + 0.6)
         + 1.4 * math.sin(x * 0.11 + 2.0) * math.cos(y * 0.09)
         + 0.5 * math.sin(x * 0.37) * math.sin(y * 0.33 + 1.0))
    # carved basin + rim hill so silhouettes differ from a pure sine field
    dx, dy = x - 300.0, y - 260.0
    h -= 26.0 * math.exp(-(dx * dx + dy * dy) / (2 * 180.0 ** 2))
    dx, dy = x + 420.0, y + 380.0
    h += 34.0 * math.exp(-(dx * dx + dy * dy) / (2 * 220.0 ** 2))
    return h


def gen_terrain(path, size, spacing):
    n = size
    extent = (n - 1) * spacing
    nverts = n * n
    nfaces = (n - 1) * (n - 1) * 2 * 3
    out = Path(path)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "w", encoding="ascii", newline="\n") as f:
        f.write("; FBX 7.3.0 project file\n")
        f.write("FBXHeaderExtension:  {\n\tFBXHeaderVersion: 1003\n")
        f.write('\tFBXVersion: 7300\n\tCreator: "fvmViewer terrain-scan '
                'generator 1.0"\n}\n')
        f.write("GlobalSettings:  {\n\tVersion: 1000\n")
        f.write('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
        f.write("Definitions:  {\n\tCount: 3\n")
        f.write('\tObjectType: "Geometry" {\n\t\tCount: 1\n\t}\n')
        f.write('\tObjectType: "Model" {\n\t\tCount: 1\n\t}\n}\n')
        f.write("Objects:  {\n")
        f.write('\tGeometry: 1, "Geometry::Terrain", "Mesh" {\n')
        f.write("\t\tVertices: *%d {\n\t\t\ta: " % (nverts * 3))
        row_vals = []
        for j in range(n):
            y = j * spacing - extent / 2.0
            row_vals.clear()
            for i in range(n):
                x = i * spacing - extent / 2.0
                row_vals.extend((x, y, terrain_height(x, y)))
            line = ",".join(f"{v:.5g}" for v in row_vals)
            f.write(line + (",\n" if j + 1 < n else "\n"))
        f.write("\t\t}\n")
        f.write("\t\tPolygonVertexIndex: *%d {\n\t\t\ta: " % nfaces)
        chunks = []
        first = True
        for j in range(n - 1):
            base_row = j * n
            for i in range(n - 1):
                a = base_row + i
                b = a + 1
                c = a + n + 1
                d = a + n
                chunks.append(f"{a},{b},{-c - 1},{a},{c},{-d - 1}")
            f.write((",\n" if not first else "") + ",\n".join(chunks) + ("\n" if j + 1 == n - 1 else ""))
            first = False
            chunks.clear()
        f.write("\t\t}\n\t}\n")
        f.write('\tModel: 2, "Model::Terrain", "Mesh" {\n')
        f.write("\t\tVersion: 232\n\t\tProperties70:  {\n")
        f.write('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",0,0,0\n')
        f.write("\t\t}\n\t}\n")
        f.write("}\nConnections:  {\n\tC: \"OO\",2,0\n\tC: \"OO\",1,2\n}\n")
    print("Generated %s: %dx%d grid (%d verts, %d tris), %.1f MB"
          % (out, n, n, nverts, (n - 1) * (n - 1) * 2, out.stat().st_size / 1e6))
    return out


# --------------------------------------------------------------------------
# mechanical: engine-rack farm of housings / gears / shafts / bolts / blades
# --------------------------------------------------------------------------

def gear_geometry(teeth=18, r_root=1.0, r_tip=1.24, thick=0.5):
    """Toothed disc along Z: alternating root/tip profile, fanned caps."""
    pts = []
    for k in range(teeth):
        a0 = 2 * math.pi * k / teeth
        a1 = a0 + math.pi / teeth
        pts.append((r_root * math.cos(a0), r_root * math.sin(a0)))
        pts.append((r_tip * math.cos(a1), r_tip * math.sin(a1)))
    np_ = len(pts)
    verts = [0.0, 0.0, -thick / 2.0]
    for u, v in pts:
        verts.extend((u, v, -thick / 2.0))
    for u, v in pts:
        verts.extend((u, v, thick / 2.0))
    verts.extend((0.0, 0.0, thick / 2.0))
    bot_c, top_c = 0, 1 + 2 * np_
    faces = []
    for i in range(np_):
        j = (i + 1) % np_
        bi, bj = 1 + i, 1 + j
        ti, tj = 1 + np_ + i, 1 + np_ + j
        _enc_tri(faces, bi, bj, tj)          # side quad, outward
        _enc_tri(faces, bi, tj, ti)
        _enc_tri(faces, bot_c, bj, bi)       # bottom cap (-z)
        _enc_tri(faces, top_c, ti, tj)       # top cap (+z)
    return verts, faces


def torus_geometry(main_r=2.2, tube_r=0.55, around=28, tube=10):
    """Closed ring in the XY plane (axis Z)."""
    verts = []
    for i in range(around):
        phi = 2 * math.pi * i / around
        for j in range(tube):
            th = 2 * math.pi * j / tube
            rr = main_r + tube_r * math.cos(th)
            verts.extend((rr * math.cos(phi), rr * math.sin(phi),
                          tube_r * math.sin(th)))
    faces = []
    for i in range(around):
        ni = (i + 1) % around
        for j in range(tube):
            nj = (j + 1) % tube
            a = i * tube + j
            b = ni * tube + j
            c = ni * tube + nj
            d = i * tube + nj
            _enc_tri(faces, a, b, c)
            _enc_tri(faces, a, c, d)
    return verts, faces


def blade_geometry():
    """Tapered blade along +Y (box topology, narrower at the tip)."""
    verts = [
        -0.25, 0.0, -0.06,   0.25, 0.0, -0.06,   0.09, 2.2, -0.025,  -0.09, 2.2, -0.025,
        -0.25, 0.0, 0.06,    0.25, 0.0, 0.06,    0.09, 2.2, 0.025,   -0.09, 2.2, 0.025,
    ]
    faces = []
    for q in _CUBE_QUADS:
        faces.extend((q[0], q[1], q[2], -q[3] - 1))
    return verts, faces


def gen_mechanical(path, units_x, units_y):
    geoms = [
        ("Housing", *torus_geometry()),
        ("Gear", *gear_geometry()),
        ("Shaft", *prism("x", 6.0, 0.35, 12)),
        ("Bolt", *prism("z", 0.5, 0.22, 6)),
        ("Blade", *blade_geometry()),
        ("Rod", *prism("z", 3.0, 0.28, 10)),
    ]
    G = {name: i for i, (name, _, _) in enumerate(geoms)}
    placements = []

    def put(name, x, y, z, rotz=0.0):
        placements.append((G[name], x, y, z, rotz))

    sx, sy = 14.0, 12.0
    for uy in range(units_y):
        for ux in range(units_x):
            cx, cy = ux * sx, uy * sy
            put("Housing", cx, cy, 3.0)
            phase = (ux * 37 + uy * 11) % 360
            for k in range(6):                       # gear ring
                a = math.radians(phase + k * 60)
                put("Gear", cx + 1.35 * math.cos(a), cy + 1.35 * math.sin(a),
                    3.0, float(phase + k * 25))
            put("Shaft", cx, cy, 3.0, 0.0)           # axis X
            put("Shaft", cx, cy, 3.0, 90.0)          # axis Y
            for k in range(12):                      # bolts on the housing face
                a = math.radians(k * 30)
                put("Bolt", cx + 2.2 * math.cos(a), cy + 2.2 * math.sin(a), 3.55)
            for k in range(16):                      # radial blades
                phi = k * 360.0 / 16.0
                a = math.radians(phi)
                put("Blade", cx + 0.55 * math.cos(a), cy + 0.55 * math.sin(a),
                    3.0, phi - 90.0)
            for k in range(8):                       # vertical piston rods
                a = math.radians(k * 45 + 22)
                put("Rod", cx + 1.6 * math.cos(a), cy + 1.6 * math.sin(a), 1.5)
    out = write_fbx(path, geoms, placements, "fvmViewer mechanical-assembly generator 1.0")
    per_unit_tris = sum(len(f) // 3 for _, _, f in geoms)
    print("Generated %s: %dx%d engine units -> %d instances, %d source tris, %.1f MB"
          % (out, units_x, units_y, len(placements), per_unit_tris,
             out.stat().st_size / 1e6))
    return out


# --------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=("city", "terrain", "mechanical"))
    parser.add_argument("output")
    parser.add_argument("--blocks-x", type=int, default=10)
    parser.add_argument("--blocks-y", type=int, default=8)
    parser.add_argument("--size", type=int, default=1024,
                        help="terrain vertices per side (default 1024)")
    parser.add_argument("--spacing", type=float, default=2.0)
    parser.add_argument("--units-x", type=int, default=20)
    parser.add_argument("--units-y", type=int, default=20)
    args = parser.parse_args()
    if args.kind == "city":
        gen_city(args.output, args.blocks_x, args.blocks_y)
    elif args.kind == "terrain":
        gen_terrain(args.output, args.size, args.spacing)
    else:
        gen_mechanical(args.output, args.units_x, args.units_y)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
