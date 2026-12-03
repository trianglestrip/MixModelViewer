#!/usr/bin/env python3
"""Dump the tile table of an .fvm file and analyze its depth layout.

Answers: do tile AABBs stack along the view axis (occlusion potential), or
does the layout only ever spread laterally (occlusion can never beat the
frustum test at tile granularity)?
"""
import struct
import sys

KIND_TILE = 10
TILE_BYTES = 48


def main(path):
    data = open(path, "rb").read()
    magic, version, flags, sec_count, geo_count, inst_count, prop_count = \
        struct.unpack_from("<IHHIIII", data, 0)
    hdr_min = struct.unpack_from("<3f", data, 24)
    hdr_max = struct.unpack_from("<3f", data, 36)
    dir_offset = struct.unpack_from("<Q", data, 48)[0]

    tiles = None
    for i in range(sec_count):
        kind, stride, off, size, count = struct.unpack_from("<IIQQQ", data, dir_offset + i * 32)
        if kind == KIND_TILE:
            tiles = [struct.unpack_from("<8f4I", data, off + j * stride)
                     for j in range(count)]
    if tiles is None:
        print("no tile table")
        return

    print(f"header: instances={inst_count} tiles={len(tiles)}")
    print(f"scene aabb: min={hdr_min} max={hdr_max}")
    ext = [hdr_max[i] - hdr_min[i] for i in range(3)]
    print(f"scene extent: x={ext[0]:.1f} y={ext[1]:.1f} z={ext[2]:.1f}")

    # Tile centers and extents.
    centers, texts = [], []
    for t in tiles:
        mn, mx = t[0:3], t[4:7]
        centers.append([(mn[i] + mx[i]) * 0.5 for i in range(3)])
        texts.append([mx[i] - mn[i] for i in range(3)])

    # Count distinct center coordinates per axis -> grid shape.
    for axis, name in enumerate("xyz"):
        vals = sorted(set(round(c[axis], 3) for c in centers))
        print(f"axis {name}: {len(vals)} distinct tile-center values, "
              f"spread {vals[0]:.1f}..{vals[-1]:.1f}, "
              f"tile ext {min(t[axis] for t in texts):.2f}..{max(t[axis] for t in texts):.2f}")

    # How many tiles share the same (x, y) center but differ in z?
    # (columns along z = depth stacking potential for the default camera,
    # which looks roughly along -y with z up)
    from collections import defaultdict
    cols = defaultdict(list)
    for c in centers:
        cols[(round(c[0], 2), round(c[1], 2))].append(c[2])
    depth_counts = [len(v) for v in cols.values() if len(v) > 1]
    print(f"(x,y) columns with >1 z layer: {len(depth_counts)}; "
          f"max layers per column: {max(depth_counts) if depth_counts else 0}")

    # Instance coverage per tile. Record layout: 8 floats then
    # instanceOffset, instanceCount, pad0, pad1 -> index 9 is the count.
    counts = [t[9] for t in tiles]
    empty = sum(1 for c in counts if c == 0)
    print(f"instances per tile: min={min(counts)} max={max(counts)} "
          f"empty tiles={empty} total={sum(counts)}")


if __name__ == "__main__":
    main(sys.argv[1])
