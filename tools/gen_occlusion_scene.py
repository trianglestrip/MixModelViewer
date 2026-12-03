#!/usr/bin/env python3
"""Generate a synthetic ASCII FBX with wall-like instance slabs.

Six dense walls (100 x 2 x 100 cubes each) are stacked along +Y with a 30-unit
gap between wall front faces. The gaps are far larger than the tile bounding
boxes the converter derives (~10 units deep), so tile AABBs from different
walls never interleave along the view axis. That makes the scene an
occlusion-friendly benchmark: the far-depth software occlusion culler can
actually drop the tiles of the walls behind the front wall, unlike the dense
stress_310k volume whose tile boxes interleave by construction.

Reuses the cube geometry / FBX writer from gen_test_fbx.py.
"""

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from gen_test_fbx import cube_geometry, fmt_array


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output")
    parser.add_argument("--walls", type=int, default=6)
    parser.add_argument("--cols", type=int, default=100, help="cubes per wall edge")
    parser.add_argument("--spacing", type=float, default=3.0)
    parser.add_argument("--wall-gap", type=float, default=30.0)
    parser.add_argument("--layers", type=int, default=2, help="cube depth per wall")
    parser.add_argument("--cube-scale", type=float, default=1.0)
    args = parser.parse_args()

    count = args.walls * args.cols * args.cols * args.layers

    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "fvmViewer occlusion scene generator 1.0"\n}\n')
    parts.append("GlobalSettings:  {\n\tVersion: 1000\n")
    parts.append('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
    parts.append("Definitions:  {\n\tCount: 2\n")
    parts.append('\tObjectType: "Geometry" {\n\t\tCount: 1\n\t}\n')
    parts.append('\tObjectType: "Model" {\n\t\tCount: %d\n\t}\n}\n' % count)
    parts.append("Objects:  {\n")

    verts, faces = cube_geometry(args.cube_scale)
    parts.append('\tGeometry: 1, "Geometry::Cube", "Mesh" {\n')
    parts.append("\t\tVertices: *24 {\n\t\t\ta: %s\n\t\t}\n" % fmt_array(verts))
    parts.append("\t\tPolygonVertexIndex: *%d {\n\t\t\ta: %s\n\t\t}\n" % (len(faces), fmt_array(faces)))
    parts.append("\t}\n")

    model_id_base = 2
    i = 0
    for w in range(args.walls):
        y0 = w * args.wall_gap
        for ix in range(args.cols):
            for iz in range(args.cols):
                for iy in range(args.layers):
                    x = ix * args.spacing
                    y = y0 + iy * args.spacing
                    z = iz * args.spacing
                    parts.append('\tModel: %d, "Model::Cube_%06d", "Mesh" {\n' % (model_id_base + i, i))
                    parts.append("\t\tVersion: 232\n")
                    parts.append("\t\tProperties70:  {\n")
                    parts.append('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",%g,%g,%g\n' % (x, y, z))
                    parts.append("\t\t}\n\t}\n")
                    i += 1

    parts.append("}\n")
    parts.append("Connections:  {\n")
    for i in range(count):
        parts.append('\tC: "OO",%d,0\n' % (model_id_base + i))
        parts.append('\tC: "OO",1,%d\n' % (model_id_base + i))
    parts.append("}\n")

    output = Path(args.output)
    output.write_text("".join(parts), encoding="ascii")
    print("Generated %s: %d instances (%d walls), %d bytes"
          % (output, count, args.walls, output.stat().st_size))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
