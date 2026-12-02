"""Generate a synthetic ASCII FBX with many instances for stress testing.

The file contains one shared cube geometry plus N Models that instance it.
ufbx reads this format natively, so fbx2fvm will produce N instances.
"""

import math
import sys
from pathlib import Path


def main():
    if len(sys.argv) < 3:
        print("Usage: gen_test_fbx.py <output.fbx> <instance_count>")
        return 1
    output = Path(sys.argv[1])
    count = int(sys.argv[2])

    # Cube corners.
    verts = [
        -1, -1, -1,  1, -1, -1,  1, 1, -1, -1, 1, -1,
        -1, -1,  1,  1, -1,  1,  1, 1,  1, -1, 1,  1,
    ]
    # Triangulated cube faces (PolygonVertexIndex uses negative index+1 for last).
    faces = [
        0, 1, 2, -3,   4, 7, 6, -5,   0, 4, 5, -1,
        1, 2, 6, -5,   3, 7, 4, -3,   3, 0, 1, -2,
    ]

    def fmt_array(values, per_line=12):
        lines = []
        for i in range(0, len(values), per_line):
            lines.append(",".join(f"{v:.6g}" for v in values[i:i + per_line]))
        return ",\n".join(lines)

    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "fvmViewer stress generator 1.0"\n}\n')
    parts.append("GlobalSettings:  {\n\tVersion: 1000\n")
    parts.append('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
    parts.append("Definitions:  {\n\tCount: 2\n")
    parts.append("\tObjectType: \"Geometry\" {\n\t\tCount: 1\n\t}\n")
    parts.append("\tObjectType: \"Model\" {\n\t\tCount: %d\n\t}\n}\n" % count)
    parts.append("Objects:  {\n")
    parts.append('\tGeometry: 1, "Geometry::SharedCube", "Mesh" {\n')
    parts.append("\t\tVertices: *24 {\n\t\t\ta: %s\n\t\t}\n" % fmt_array(verts))
    parts.append("\t\tPolygonVertexIndex: *%d {\n\t\t\ta: %s\n\t\t}\n" % (len(faces), fmt_array(faces)))
    parts.append("\t}\n")

    grid = int(math.ceil(count ** (1 / 3)))
    for i in range(count):
        x = (i % grid) * 3.0
        y = ((i // grid) % grid) * 3.0
        z = (i // (grid * grid)) * 3.0
        parts.append('\tModel: %d, "Model::Cube_%06d", "Mesh" {\n' % (i + 2, i))
        parts.append("\t\tVersion: 232\n")
        parts.append("\t\tProperties70:  {\n")
        parts.append('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",%g,%g,%g\n' % (x, y, z))
        parts.append("\t\t}\n\t}\n")
    parts.append("}\n")
    # FBX connection syntax is C:"OO",child,parent. A mesh is attached to a
    # model by connecting the Geometry (child) to the Model (parent).
    parts.append("Connections:  {\n")
    for i in range(count):
        model_id = i + 2
        parts.append("\tC: \"OO\",%d,0\n" % model_id)
        parts.append("\tC: \"OO\",1,%d\n" % model_id)
    parts.append("}\n")

    output.write_text("".join(parts), encoding="ascii")
    print(f"Generated {output} with {count} instances, {output.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
