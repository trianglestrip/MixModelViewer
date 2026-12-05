#!/usr/bin/env python3
"""Generate a synthetic underground pipe-network FBX for stress testing.

Scene: a city-block grid with N x N manholes per layer, vertical manhole
shafts and horizontal pipe runs along every grid edge, repeated over L buried
layers at different depths. This is the infrastructure workload shape the
viewer was missing: long thin geometry, very high instance counts, and dense
occlusion between layers when viewed from above.

Geometry is shared: four pipe radii and one manhole shaft, so the FVM should
report a handful of geometries with tens of thousands of instances each.

Usage:
  python tools/gen_pipe_network_fbx.py assets/models/pipe_network.fbx
  python tools/gen_pipe_network_fbx.py assets/models/pipe_network.fbx --grid 200 --layers 3
"""

import argparse
import math
from pathlib import Path

SIDES = 10


def ring(radius, offset):
    return [(radius * math.cos(2 * math.pi * i / SIDES),
             radius * math.sin(2 * math.pi * i / SIDES), offset)
            for i in range(SIDES)]


def _ring(radius):
    return [(radius * math.cos(2 * math.pi * i / SIDES),
             radius * math.sin(2 * math.pi * i / SIDES)) for i in range(SIDES)]


def _prism(axis, length, radius):
    """Closed prism along `axis` ('x' or 'z'), centred on the origin.

    Returns FBX-style (vertices, polygon_vertex_indices) with consistent
    outward winding: ring 0 at -length/2, ring 1 at +length/2, side quads
    split into two triangles, and both caps fanned from ring vertex 0. The
    previous version encoded the second cap's last index wrongly, producing
    8 degenerate triangles per cap and leaving every pipe open.
    """
    ring = _ring(radius)
    verts = []
    for off in (-length / 2.0, length / 2.0):
        for u, v in ring:
            if axis == "x":
                verts.extend((off, u, v))
            else:
                verts.extend((u, v, off))
    tris = []
    for i in range(SIDES):
        j = (i + 1) % SIDES
        a, b = i, j
        c, d = SIDES + j, SIDES + i
        tris.append((a, b, c))
        tris.append((a, c, d))
    for i in range(1, SIDES - 1):
        tris.append((0, i + 1, i))              # bottom cap, faces -axis
        tris.append((SIDES, SIDES + i, SIDES + i + 1))  # top cap, faces +axis
    faces = []
    for t in tris:
        # The last vertex of an FBX polygon is encoded as ~index = -index-1.
        faces.extend([t[0], t[1], -(t[2] + 1)])
    return verts, faces


def cylinder_x(length, radius):
    return _prism("x", length, radius)


def cylinder_z(height, radius):
    return _prism("z", height, radius)


def fmt_array(values, per_line=12):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append(",".join(f"{v:.6g}" for v in values[i:i + per_line]))
    return ",\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output")
    parser.add_argument("--grid", type=int, default=200,
                        help="manholes per axis per layer (default: 200)")
    parser.add_argument("--layers", type=int, default=3,
                        help="buried pipe layers (default: 3)")
    parser.add_argument("--cell", type=float, default=12.0,
                        help="grid spacing in metres (default: 12)")
    parser.add_argument("--layer-depth", type=float, default=4.0,
                        help="depth between layers in metres (default: 4)")
    args = parser.parse_args()

    n = args.grid
    layers = args.layers
    cell = args.cell
    pipe_length = cell
    pipe_radii = (0.2, 0.3, 0.4, 0.5)

    # Geometry table: pipes along X (index 0..3), then the manhole shaft.
    geoms = []
    for r in pipe_radii:
        geoms.append((f"Pipe_{r:.1f}", *cylinder_x(pipe_length, r)))
    geoms.append(("Manhole", *cylinder_z(3.0, 1.2)))
    pipe_geo_base = 0
    manhole_geo = len(pipe_radii)

    manholes_per_layer = n * n
    pipes_per_layer = 2 * n * (n - 1)
    count = layers * (manholes_per_layer + pipes_per_layer)

    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "fvmViewer pipe-network generator 1.0"\n}\n')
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
    model = 0

    def emit_model(geometry, x, y, z, rot_z_deg=0.0):
        nonlocal model
        idx = model
        parts.append('\tModel: %d, "Model::Part_%07d", "Mesh" {\n'
                     % (model_id_base + idx, idx))
        parts.append("\t\tVersion: 232\n")
        parts.append("\t\tProperties70:  {\n")
        parts.append('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",%g,%g,%g\n'
                     % (x, y, z))
        if rot_z_deg:
            parts.append('\t\t\tP: "Lcl Rotation", "Lcl Rotation", "", "A",0,0,%g\n'
                         % rot_z_deg)
        parts.append("\t\t}\n\t}\n")
        model += 1
        return geometry, idx

    placements = []
    for layer in range(layers):
        depth = -(layer + 1) * args.layer_depth
        for iy in range(n):
            for ix in range(n):
                x = ix * cell
                y = iy * cell
                placements.append(emit_model(manhole_geo, x, y, depth))
                if ix + 1 < n:
                    g = pipe_geo_base + (ix + iy + layer) % len(pipe_radii)
                    placements.append(emit_model(g, x, y, depth))
                if iy + 1 < n:
                    g = pipe_geo_base + (ix + iy + layer + 2) % len(pipe_radii)
                    placements.append(emit_model(g, x, y, depth, 90.0))

    parts.append("}\n")
    parts.append("Connections:  {\n")
    for geom_id, model_idx in placements:
        model_id = model_id_base + model_idx
        parts.append('\tC: "OO",%d,0\n' % model_id)
        parts.append('\tC: "OO",%d,%d\n' % (geom_id + 1, model_id))
    parts.append("}\n")

    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("".join(parts), encoding="ascii")
    print("Generated %s: grid=%d layers=%d -> %d instances (%d manholes, "
          "%d pipes), %.1f MB"
          % (out, n, layers, len(placements),
             layers * manholes_per_layer, layers * pipes_per_layer,
             out.stat().st_size / 1e6))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
