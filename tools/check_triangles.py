"""Check an .fvm for degenerate triangles (index-space bug evidence).

Usage: python tools/check_triangles.py <model.fvm>

A triangle is degenerate when two of its three indices are equal. The old
converter fallback wrote vertex-space indices into the scratch buffer, which
the emit loop dereferenced through mesh->vertex_indices a second time; the
result was triangles built from wrong (often repeated) vertices - the
"scrambled faces" seen on real models. This script reports the degenerate
fraction per geometry so a before/after comparison is a single number.
"""

import struct
import sys

HEADER = 64
SECTION_ENTRY = 32
GEOMETRY_ENTRY = 56


def main():
    data = open(sys.argv[1], "rb").read()
    (magic, version, flags, section_count, geometry_count,
     _inst, _prop) = struct.unpack_from("<IHHIIII", data, 0)
    assert magic == 0x334D5646, hex(magic)
    (dir_off,) = struct.unpack_from("<Q", data, 48)
    secs = {}
    for i in range(section_count):
        kind, stride, offset, size, count = struct.unpack_from(
            "<IIQQQ", data, dir_off + SECTION_ENTRY * i)
        secs[kind] = (offset, size, count)

    geo_off = secs[1][0]
    total_tris = 0
    total_degenerate = 0
    for g in range(geometry_count):
        (name_off, name_len, v_off, v_count, i_off, i_count,
         _p0, _p1) = struct.unpack_from("<IIIIIIII", data, geo_off + GEOMETRY_ENTRY * g)
        name = data[secs[9][0] + name_off: secs[9][0] + name_off + name_len].decode(errors="replace")
        indices = struct.unpack_from(f"<{i_count}I", data, secs[4][0] + i_off * 4)
        degenerate = 0
        edges = {}
        for t in range(i_count // 3):
            a, b, c = indices[t * 3: t * 3 + 3]
            if a == b or b == c or a == c:
                degenerate += 1
            for e in ((a, b), (b, c), (c, a)):
                key = (min(e), max(e))
                edges[key] = edges.get(key, 0) + 1
        # Closed-manifold check: every undirected edge of a watertight mesh
        # must appear exactly twice. Wrong index combinations (the old
        # double-dereference bug) break this even when no index repeats.
        once = sum(1 for v in edges.values() if v == 1)
        gt2 = sum(1 for v in edges.values() if v == 2)
        bad = sum(1 for v in edges.values() if v > 2)
        tris = i_count // 3
        total_tris += tris
        total_degenerate += degenerate
        pct = 100.0 * degenerate / tris if tris else 0.0
        print(f"  {name[:28]:<28} verts={v_count:<8} tris={tris:<8} "
              f"degenerate={degenerate} ({pct:.2f}%) "
              f"edges: 1x={once} 2x={gt2} >2x={bad}")
    pct = 100.0 * total_degenerate / total_tris if total_tris else 0.0
    print(f"TOTAL geometries={geometry_count} tris={total_tris} "
          f"degenerate={total_degenerate} ({pct:.3f}%)")


if __name__ == "__main__":
    main()
