#!/usr/bin/env python3
"""Sanity-check an FVM: instance world positions vs header AABB.

Parses the section directory, geometry table and instance array directly,
then computes each instance's world-space AABB (t + scale * geometry box)
and reports outliers far outside the header AABB. Also verifies per-geometry
int16 quantization ranges (saturated vertices would break unquantization).
"""
import struct
import sys

KIND_NAMES = {1: "geomTable", 2: "positions", 3: "normals", 4: "indices",
              5: "instances", 6: "propNames", 7: "propRanges", 8: "propValues",
              9: "strings", 10: "tiles", 11: "colors", 12: "proxies", 13: "edges"}


def main(path):
    with open(path, "rb") as f:
        data = f.read()
    magic, version, flags, section_count, geom_count, inst_count, prop_count = \
        struct.unpack_from("<IHHIIII", data, 0)
    mn = struct.unpack_from("<3f", data, 24)
    mx = struct.unpack_from("<3f", data, 36)
    print(f"header: geom={geom_count} inst={inst_count} flags={flags:#x}")
    print(f"header aabb min={mn} max={mx}")

    # section directory
    entries = {}
    dir_off = struct.unpack_from("<Q", data, 48)[0]
    for i in range(section_count):
        kind, stride, off, size, count = struct.unpack_from("<IIQQQ", data, dir_off + i * 32)
        entries[kind] = (stride, off, size, count)
        print(f"section {KIND_NAMES.get(kind, kind)}: stride={stride} off={off} size={size} count={count}")

    gstride, goff, gsize, gcount = entries[1]
    assert gstride == 56, gstride
    strings_sec = entries.get(9)
    soff = strings_sec[1] if strings_sec else None
    ssize = strings_sec[2] if strings_sec else 0
    geoms = []
    for g in range(gcount):
        raw = struct.unpack_from("<IIIIIIII3f3f", data, goff + g * 56)
        name_off, name_len, v_off, v_count, i_off, i_count = raw[:6]
        gmin, gext = raw[8:11], raw[11:14]
        name = ""
        if soff is not None and name_len and name_off + name_len <= ssize:
            name = data[soff + name_off:soff + name_off + name_len].decode(
                "utf-8", "replace")
        geoms.append((v_off, v_count, i_off, i_count, gmin, gext, name))

    named = sum(1 for g in geoms if g[6])
    print(f"geometry names: {named}/{gcount} non-empty")
    if named:
        print("  e.g.", [g[6] for g in geoms[:5] if g[6]])

    # instance sanity: world AABB per instance
    istride, ioff, isize, icount = entries[5]
    assert istride == 48
    far = 0
    worst = None
    bad_q = 0
    bad_scale = 0
    first_bad = None
    for i in range(icount):
        q = struct.unpack_from("<4f", data, ioff + i * 48)
        t = struct.unpack_from("<3f", data, ioff + i * 48 + 16)
        (scale,) = struct.unpack_from("<f", data, ioff + i * 48 + 28)
        gid = struct.unpack_from("<I", data, ioff + i * 48 + 32)[0]
        qlen = sum(v * v for v in q) ** 0.5
        if not (0.5 < qlen < 1.5):
            bad_q += 1
            if first_bad is None:
                first_bad = ("q", i, q, t, scale, gid)
        if not (0.01 < scale < 100.0):
            bad_scale += 1
            if first_bad is None:
                first_bad = ("scale", i, q, t, scale, gid)
        gmin, gext = geoms[gid][4], geoms[gid][5]
        # Instance transform matches the renderer's GLSL quatToMat3 (column
        # vectors: (R*p)[row] = sum_col m[col*3+row]*p[col]) exactly like
        # fbx2fvm's expandInstanceAabb, so the world bounds checked here are
        # what the viewer really draws - not a no-rotation approximation.
        x, y, z, w = q
        m2 = (
            1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w),
            2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w),
            2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y),
        )
        lo = [1e30] * 3
        hi = [-1e30] * 3
        for corner in range(8):
            p = (
                gmin[0] + (gext[0] if corner & 1 else 0.0),
                gmin[1] + (gext[1] if corner & 2 else 0.0),
                gmin[2] + (gext[2] if corner & 4 else 0.0),
            )
            for c in range(3):
                wv = t[c] + scale * (m2[0 * 3 + c] * p[0] + m2[1 * 3 + c] * p[1]
                                     + m2[2 * 3 + c] * p[2])
                lo[c] = min(lo[c], wv)
                hi[c] = max(hi[c], wv)
        out = 0.0
        for c in range(3):
            if hi[c] < mn[c] - 1.0:
                out = max(out, mn[c] - hi[c])
            if lo[c] > mx[c] + 1.0:
                out = max(out, lo[c] - mx[c])
        if out > far:
            far = out
            worst = (i, gid, t, scale, lo, hi)
    print(f"instances outside header AABB: worst excess = {far:.2f}")
    if worst and far > 1.0:
        i, gid, t, scale, lo, hi = worst
        print(f"  worst: inst={i} geom={gid} t={t} scale={scale} lo={lo} hi={hi}")
    print(f"bad quaternion length: {bad_q}/{icount}")
    print(f"bad scale: {bad_scale}/{icount}")
    if first_bad:
        print(f"  first bad: kind={first_bad[0]} inst={first_bad[1]} q={first_bad[2]} "
              f"t={first_bad[3]} scale={first_bad[4]} geom={first_bad[5]}")
    # sample a few instances for eyeballing
    for i in (0, icount // 2, icount - 1):
        q = struct.unpack_from("<4f", data, ioff + i * 48)
        t = struct.unpack_from("<3f", data, ioff + i * 48 + 16)
        (scale,) = struct.unpack_from("<f", data, ioff + i * 48 + 28)
        gid = struct.unpack_from("<I", data, ioff + i * 48 + 32)[0]
        print(f"  sample inst {i}: q={q} t={t} scale={scale} geom={gid}")

    # geometry quantization saturation check
    pstride, poff, psize, pcount = entries[2]
    sat = 0
    sat_geoms = []
    for gid, (v_off, v_count, i_off, i_count, gmin, gext, _name) in enumerate(geoms):
        if v_count == 0:
            continue
        base = poff + v_off * 6
        n_sat = 0
        for v in range(v_count):
            x, y, z = struct.unpack_from("<3h", data, base + v * 6)
            if 32766 <= abs(x) and 32766 <= abs(y) and 32766 <= abs(z):
                n_sat += 1
        if n_sat > v_count * 0.02:  # >2% fully saturated vertices
            sat += 1
            sat_geoms.append((gid, v_count, n_sat, gmin, gext))
    print(f"geometries with saturated int16 vertices: {sat}/{gcount}")
    for gid, vc, ns, gmin, gext in sat_geoms[:5]:
        print(f"  geom {gid}: verts={vc} saturated={ns} min={gmin} ext={gext}")

    # largest geometry extents (flying-vertex candidates)
    big = sorted(geoms, key=lambda g: max(g[5]), reverse=True)[:5]
    print("largest geometry extents:")
    for g in big:
        gid = geoms.index(g)
        v_off, v_count, i_off, i_count, gmin, gext, _name = g
        print(f"  geom {gid}: verts={v_count} min={gmin} ext={gext}")


if __name__ == "__main__":
    main(sys.argv[1])
