"""Generate a synthetic ASCII FBX with many instances for stress testing.

The file contains one shared cube geometry plus N Models that instance it.
ufbx reads this format natively, so fbx2fvm will produce N instances.

With --geometries the scene is split over several distinct geometries, each
with its own vertex data. That exercises the multi-geometry indirect draw
path (one draw command per geometry) and the per-frame reset of the
per-geometry instance counts.
"""

import argparse
import math
from pathlib import Path


def cube_geometry(scale):
    """Return (vertices, polygon_vertex_indices) for a unit cube scaled by `scale`."""
    verts = [
        -1, -1, -1, 1, -1, -1, 1, 1, -1, -1, 1, -1,
        -1, -1, 1, 1, -1, 1, 1, 1, 1, -1, 1, 1,
    ]
    verts = [v * scale for v in verts]
    # PolygonVertexIndex uses negative index+1 for the last vertex of a face.
    faces = [
        0, 1, 2, -3, 4, 7, 6, -5, 0, 4, 5, -1,
        1, 2, 6, -5, 3, 7, 4, -3, 3, 0, 1, -2,
    ]
    return verts, faces


def fmt_array(values, per_line=12):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append(",".join(f"{v:.6g}" for v in values[i:i + per_line]))
    return ",\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output")
    parser.add_argument("instance_count", type=int)
    parser.add_argument("--geometries", type=int, default=1,
                        help="number of distinct mesh geometries (default: 1)")
    args = parser.parse_args()

    output = Path(args.output)
    count = args.instance_count
    geometry_count = max(1, args.geometries)

    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "fvmViewer stress generator 1.0"\n}\n')
    parts.append("GlobalSettings:  {\n\tVersion: 1000\n")
    parts.append('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
    parts.append("Definitions:  {\n\tCount: %d\n" % (geometry_count + 1))
    parts.append('\tObjectType: "Geometry" {\n\t\tCount: %d\n\t}\n' % geometry_count)
    parts.append('\tObjectType: "Model" {\n\t\tCount: %d\n\t}\n}\n' % count)
    parts.append("Objects:  {\n")

    # Geometry ids start at 1; Model ids follow the geometries.
    model_id_base = geometry_count + 1
    for g in range(geometry_count):
        verts, faces = cube_geometry(1.0 - 0.1 * (g % 8))
        parts.append('\tGeometry: %d, "Geometry::Cube_%03d", "Mesh" {\n' % (g + 1, g))
        parts.append("\t\tVertices: *24 {\n\t\t\ta: %s\n\t\t}\n" % fmt_array(verts))
        parts.append("\t\tPolygonVertexIndex: *%d {\n\t\t\ta: %s\n\t\t}\n" % (len(faces), fmt_array(faces)))
        parts.append("\t}\n")

    grid = int(math.ceil(count ** (1 / 3)))
    for i in range(count):
        x = (i % grid) * 3.0
        y = ((i // grid) % grid) * 3.0
        z = (i // (grid * grid)) * 3.0
        parts.append('\tModel: %d, "Model::Cube_%06d", "Mesh" {\n' % (model_id_base + i, i))
        parts.append("\t\tVersion: 232\n")
        parts.append("\t\tProperties70:  {\n")
        parts.append('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",%g,%g,%g\n' % (x, y, z))
        parts.append("\t\t}\n\t}\n")
    parts.append("}\n")

    # FBX connection syntax is C:"OO",child,parent. A mesh is attached to a
    # model by connecting the Geometry (child) to the Model (parent).
    parts.append("Connections:  {\n")
    for i in range(count):
        model_id = model_id_base + i
        geometry_id = 1 + (i % geometry_count)
        parts.append('\tC: "OO",%d,0\n' % model_id)
        parts.append('\tC: "OO",%d,%d\n' % (geometry_id, model_id))
    parts.append("}\n")

    output.write_text("".join(parts), encoding="ascii")
    print("Generated %s with %d instances over %d geometries, %d bytes"
          % (output, count, geometry_count, output.stat().st_size))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
