"""Convert an IFC BIM file to ASCII FBX for fbx2fvm.

Walks every IfcProduct with a representation, tessellates it with
ifcopenshell.geom and writes one shared Geometry per unique local mesh
(hashed on the formatted vertex/face text - repeated fittings, valves and
supports dedupe well) plus one Model per product carrying the object
placement decomposed into Lcl Translation / Lcl Rotation / Lcl Scaling.

Output follows the exact ASCII FBX 7.3 subset that gen_test_fbx.py proved
ufbx reads natively, so fbx2fvm ingests it unchanged.

Requires Python 3.12 (ifcopenshell wheels): run with
  C:/Users/<user>/AppData/Local/Programs/Python/Python312/python.exe
"""

import argparse
import hashlib
import math
import os
import time
from pathlib import Path

import ifcopenshell
import ifcopenshell.geom


def fmt_array(values, per_line=12):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append(",".join(f"{v:.6g}" for v in values[i:i + per_line]))
    return ",\n".join(lines)


def matrix_data(shape):
    """Return (rows, translation, R3) or None when the transform is identity.

    ifcopenshell 0.8/0.9 expose transformation.matrix as either a flat
    16-float tuple (column-major 4x4 - the common case) or a nested 3x4
    tuple whose rows end with the translation. Both are handled here.
    """
    m = shape.transformation.matrix
    data = getattr(m, "data", m)

    if isinstance(data, (tuple, list)) and len(data) == 16 and \
            all(isinstance(v, (int, float)) for v in data):
        cols = [data[0:4], data[4:8], data[8:12], data[12:16]]
        rows = [[cols[c][r] for c in range(4)] for r in range(4)]
        t = (rows[0][3], rows[1][3], rows[2][3])
        r3 = [rows[0][:3], rows[1][:3], rows[2][:3]]
        return rows, t, r3

    try:
        rows = tuple(tuple(float(x) for x in row) for row in data)
    except TypeError:
        return None
    if len(rows) == 3 and all(len(r) == 4 for r in rows):
        t = (rows[0][3], rows[1][3], rows[2][3])
        r3 = [list(r[:3]) for r in rows]
        return rows, t, r3
    if len(rows) == 4 and all(len(r) == 3 for r in rows):
        t = (rows[0][2], rows[1][2], rows[2][2])
        r3 = [list(r[:2]) for r in rows]
        return rows, t, r3
    return None


def decompose_trs(r3):
    """Split a 3x3 row-major matrix into (euler_deg_xyz, scale_xyz).

    Verifies R/scale stays orthonormal; returns None on a badly shaped
    matrix so the caller can fall back to identity rotation.
    """
    cols = [[r3[r][c] for r in range(3)] for c in range(3)]
    scale = [math.sqrt(sum(v * v for v in col)) for col in cols]
    if min(scale) < 1e-9:
        return None
    norm = [[cols[c][r] / scale[c] for c in range(3)] for r in range(3)]
    # Orthonormality: R^T R == I
    err = 0.0
    for c1 in range(3):
        for c2 in range(3):
            dot = sum(norm[r][c1] * norm[r][c2] for r in range(3))
            err = max(err, abs(dot - (1.0 if c1 == c2 else 0.0)))
    if err > 1e-3:
        return None
    # Euler XYZ (FBX default rotation order): R = Rz * Ry * Rx
    r02 = max(-1.0, min(1.0, norm[0][2]))
    y = math.asin(r02)
    if abs(r02) < 0.9999:
        x = math.atan2(-norm[1][2], norm[2][2])
        z = math.atan2(-norm[0][1], norm[0][0])
    else:
        x = math.atan2(norm[1][0], norm[1][1])
        z = 0.0
    deg = [math.degrees(a) for a in (x, y, z)]
    return deg, scale


def build_fbx(input_path, output_path, max_products=0, skip=0, threads=0):
    """Tessellate an IFC file and write an ASCII FBX. Returns (geoms, models).

    Uses ifcopenshell's streaming iterator with num_threads workers: element
    tessellations run in parallel C++ threads while only the current shape
    lives in Python, so peak memory stays near one product's geometry instead
    of the whole building.
    """
    settings = ifcopenshell.geom.settings()
    try:
        settings.set("use-world-coords", False)
    except Exception:
        settings.set(settings.USE_WORLD_COORDS, False)

    model = ifcopenshell.open(str(input_path))
    # IfcAnnotation/IfcSpace carry 2D notes and unplaced volumes, not 3D
    # solids; ifcopenshell rejects every one of them ("No suitable
    # IfcRepresentation found") and the attempts only waste time.
    skip_types = {"IfcAnnotation", "IfcSpace"}
    products = [p for p in model.by_type("IfcProduct")
                if p.Representation is not None and p.is_a() not in skip_types]
    total = len(products)
    if skip:
        products = products[skip:]
    if max_products:
        products = products[:max_products]
    print(f"[ifc2fbx] {total} products with representation, processing {len(products)}")

    if threads <= 0:
        threads = os.cpu_count() or 8

    geometries = []          # (verts_text, faces_text, vert_count)
    geo_index = {}           # md5 -> geometry id (1-based)
    models = []              # (label, geometry_id, shape, rgb, alpha)

    started = time.time()
    ok = failed = 0
    it = ifcopenshell.geom.iterator(settings, model, num_threads=threads,
                                    include=products)
    if not it.initialize():
        print("[ifc2fbx] iterator failed to initialize")
        return 0, 0
    while True:
        shape = it.get()
        try:
            verts = list(shape.geometry.verts)
            faces = list(shape.geometry.faces)
        except Exception:
            failed += 1
            if not it.next():
                break
            continue
        if not verts or not faces:
            failed += 1
            if not it.next():
                break
            continue
        ok += 1

        verts_text = fmt_array(verts)
        # Triangulated faces -> PolygonVertexIndex with the last index negated.
        poly = list(faces)
        for j in range(2, len(poly), 3):
            poly[j] = ~poly[j]
        faces_text = fmt_array(poly)

        key = hashlib.md5((verts_text + "|" + faces_text).encode("ascii")).hexdigest()
        gid = geo_index.get(key)
        if gid is None:
            geometries.append((verts_text, faces_text, len(verts) // 3))
            gid = len(geometries)
            geo_index[key] = gid

        # The iterator shape carries the product's GlobalId, not the entity;
        # resolve it once for the Model label (products are cached by
        # ifcopenshell so this is a dict hit, not a file re-parse).
        product = model.by_guid(shape.guid)

        # Surface style color: the first IfcSurfaceStyle of the product's
        # representation. The iterator exposes it as shape.geometry.materials
        # with get_color() (SWIG wrapper - r/g/b are methods, transparency is
        # a float). Missing styles fall back to white.
        rgb = (1.0, 1.0, 1.0)
        alpha = 1.0
        mats = shape.geometry.materials
        if mats:
            try:
                c = mats[0].get_color()
                rgb = (float(c.r()), float(c.g()), float(c.b()))
            except Exception:
                rgb = (1.0, 1.0, 1.0)
            # IFC transparency 1.0 = fully see-through; the FBX
            # TransparencyFactor uses the same convention (fbx2fvm converts
            # it back to opacity as 1 - factor).
            try:
                t = float(mats[0].transparency)
                if math.isnan(t) or t < 0.0:
                    t = 0.0
                alpha = max(0.0, min(1.0, 1.0 - t))
            except Exception:
                alpha = 1.0

        models.append((f"{product.is_a()}_{product.id()}", gid, shape, rgb, alpha))

        done = ok + failed
        if done % 2000 == 0:
            rate = done / max(time.time() - started, 1e-9)
            print(f"[ifc2fbx] {done}/{len(products)} ({rate:.0f}/s) "
                  f"unique-geom={len(geometries)} ok={ok} failed={failed}")

        if not it.next():
            break

    print(f"[ifc2fbx] shapes ok={ok} failed={failed} unique-geometries={len(geometries)} "
          f"in {time.time() - started:.1f}s (threads={threads})")

    geo_count = len(geometries)
    model_id_base = geo_count + 1

    # One FBX material per unique (rgb, alpha) style - S1 has ~26 colors over
    # 16k products, so deduplication keeps the FBX small. IDs start past the
    # highest model id to avoid collisions.
    mat_index = {}  # (r, g, b, a) -> material id
    for _, _, _, rgb, alpha in models:
        key = (rgb, alpha)
        if key not in mat_index:
            mat_index[key] = 0  # assigned below, after all model ids exist
    mat_id_base = geo_count + len(models) + 1000
    for i, key in enumerate(mat_index):
        mat_index[key] = mat_id_base + i

    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "fvmViewer ifc2fbx 1.0"\n}\n')
    parts.append("GlobalSettings:  {\n\tVersion: 1000\n")
    parts.append('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
    parts.append("Definitions:  {\n\tCount: %d\n" % (geo_count + len(models) + len(mat_index)))
    parts.append('\tObjectType: "Geometry" {\n\t\tCount: %d\n\t}\n' % geo_count)
    parts.append('\tObjectType: "Material" {\n\t\tCount: %d\n\t}\n' % len(mat_index))
    parts.append('\tObjectType: "Model" {\n\t\tCount: %d\n\t}\n}\n' % len(models))
    parts.append("Objects:  {\n")

    for gid, (verts_text, faces_text, nverts) in enumerate(geometries, start=1):
        nfaces = faces_text.count(",") + 1
        parts.append('\tGeometry: %d, "Geometry::Ifc_%06d", "Mesh" {\n' % (gid, gid))
        parts.append("\t\tVertices: *%d {\n\t\t\ta: %s\n\t\t}\n" % (nverts * 3, verts_text))
        parts.append("\t\tPolygonVertexIndex: *%d {\n\t\t\ta: %s\n\t\t}\n" % (nfaces, faces_text))
        parts.append("\t}\n")

    for (rgb, alpha), mid in sorted(mat_index.items(), key=lambda kv: kv[1]):
        parts.append('\tMaterial: %d, "Material::ifc_style_%d", "" {\n' % (mid, mid))
        parts.append('\t\tVersion: 102\n\t\tShadingModel: "phong"\n')
        parts.append("\t\tProperties70:  {\n")
        parts.append('\t\t\tP: "DiffuseColor", "Color", "", "A",%g,%g,%g\n' % rgb)
        # TransparencyFactor: 1 - opacity (fbx2fvm converts it back). 0 for
        # opaque styles so the line stays out of fully opaque materials.
        if alpha < 0.999:
            parts.append('\t\t\tP: "TransparencyFactor", "Number", "", "A",%g\n'
                         % (1.0 - alpha))
        parts.append("\t\t}\n\t}\n")

    conn = []
    identity_fallback = 0
    for n, (label, gid, shape, rgb, alpha) in enumerate(models):
        mid = model_id_base + n
        mat_id = mat_index[(rgb, alpha)]
        t = (0.0, 0.0, 0.0)
        rot = (0.0, 0.0, 0.0)
        scale = (1.0, 1.0, 1.0)
        mres = matrix_data(shape)
        if mres is None:
            identity_fallback += 1
        else:
            _, tr, r3 = mres
            t = tr
            d = decompose_trs(r3)
            if d is None:
                identity_fallback += 1
            else:
                rot, scale = d
        parts.append('\tModel: %d, "Model::%s", "Mesh" {\n' % (mid, label))
        parts.append("\t\tVersion: 232\n")
        parts.append("\t\tProperties70:  {\n")
        parts.append('\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",%g,%g,%g\n' % t)
        if any(abs(v) > 1e-4 for v in rot):
            parts.append('\t\t\tP: "Lcl Rotation", "Lcl Rotation", "", "A",%g,%g,%g\n' % tuple(rot))
        if any(abs(v - 1.0) > 1e-4 for v in scale):
            parts.append('\t\t\tP: "Lcl Scaling", "Lcl Scaling", "", "A",%g,%g,%g\n' % tuple(scale))
        parts.append("\t\t}\n\t}\n")
        conn.append((gid, mid, mat_id))

    parts.append("}\n")
    parts.append("Connections:  {\n")
    for gid, mid, mat_id in conn:
        parts.append('\tC: "OO",%d,0\n' % mid)
        parts.append('\tC: "OO",%d,%d\n' % (gid, mid))
        parts.append('\tC: "OO",%d,%d\n' % (mat_id, mid))
    parts.append("}\n")

    output = Path(output_path)
    output.write_text("".join(parts), encoding="ascii")
    print(f"[ifc2fbx] wrote {output} ({output.stat().st_size / 1e6:.1f} MB): "
          f"{geo_count} geometries, {len(models)} models, {len(mat_index)} materials, "
          f"identity-fallback={identity_fallback}")
    return geo_count, len(models)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input")
    parser.add_argument("output")
    parser.add_argument("--max-products", type=int, default=0,
                        help="limit products for a quick pipeline check")
    parser.add_argument("--skip", type=int, default=0)
    parser.add_argument("--threads", type=int, default=0,
                        help="tessellation worker threads (0 = all cores)")
    args = parser.parse_args()
    build_fbx(args.input, args.output, args.max_products, args.skip, args.threads)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
