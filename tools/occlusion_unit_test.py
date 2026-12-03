#!/usr/bin/env python3
"""Exact Python replica of OcclusionCuller's algorithm (occlusion.cpp) for
algorithm-level validation: a 2-tile scene, camera outside, back tile must
be occluded. Mirrors compute() / projectTile() / rasterizeTile() 1:1.
"""
import math
import struct

INF = float("inf")
W, H = 160, 90

# --- glm-style perspectiveZO (right-handed, depth [0,1]) + lookAtRH --------
def perspective_zo(fovy, aspect, n, f):
    tan_half = math.tan(fovy / 2.0)
    m = [[0.0] * 4 for _ in range(4)]
    m[0][0] = 1.0 / (aspect * tan_half)
    m[1][1] = 1.0 / tan_half
    # glm: RH + zero depth -> z' = f/(n-f)*z, w' = -z  (so z in [0,1])
    m[2][2] = f / (n - f)
    m[2][3] = -1.0
    m[3][2] = f * n / (n - f)
    return m  # column-major stored as m[col][row]


def look_at_rh(eye, center, up):
    f = norm(sub(center, eye))
    s = norm(cross(f, up))
    u = cross(s, f)
    m = [[0.0] * 4 for _ in range(4)]
    # Column-major storage m[col][row]: row 0 = s, row 1 = u, row 2 = -f;
    # the translation lives in column 3 (m[3][r]).
    m[0][0], m[1][0], m[2][0] = s[0], s[1], s[2]
    m[0][1], m[1][1], m[2][1] = u[0], u[1], u[2]
    m[0][2], m[1][2], m[2][2] = -f[0], -f[1], -f[2]
    m[3][0], m[3][1], m[3][2] = -dot(s, eye), -dot(u, eye), dot(f, eye)
    m[3][3] = 1.0
    return m


def mul(a, b):
    # a*b, both column-major m[col][row]
    out = [[0.0] * 4 for _ in range(4)]
    for c in range(4):
        for r in range(4):
            out[c][r] = sum(a[k][r] * b[c][k] for k in range(4))
    return out


def sub(a, b):
    return [a[i] - b[i] for i in range(3)]


def cross(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def dot(a, b):
    return sum(a[i] * b[i] for i in range(len(a)))


def norm(a):
    l = math.sqrt(dot(a, a))
    return [a[i] / l for i in range(3)]


def build_frustum(m):
    # Gribb-Hartmann from column-major clip matrix m[col][row]
    p = [m[c][r] for c in range(4) for r in range(4)]  # p[4c+r] = m[c][r]
    # p[i] with i = 4*col + row -> p[4c+r]
    def g(r):
        return [p[4 * c + r] for c in range(4)]
    rows = [g(i) for i in range(4)]
    planes = [
        [rows[3][i] + rows[0][i] for i in range(4)],  # left
        [rows[3][i] - rows[0][i] for i in range(4)],  # right
        [rows[3][i] + rows[1][i] for i in range(4)],  # bottom
        [rows[3][i] - rows[1][i] for i in range(4)],  # top
        [rows[3][i] + rows[2][i] for i in range(4)],  # near
        [rows[3][i] - rows[2][i] for i in range(4)],  # far
    ]
    out = []
    for pl in planes:
        l = math.sqrt(sum(v * v for v in pl[:3])) + 1e-8
        out.append([v / l for v in pl])
    return out


KINF = INF
KFACES = [
    (0, 1, 3, 2),
    (4, 5, 7, 6),
    (0, 1, 5, 4),
    (2, 3, 7, 6),
    (0, 2, 6, 4),
    (1, 3, 7, 5),
]


def corner_of(mn, mx, i):
    return [
        mx[0] if i & 4 else mn[0],
        mx[1] if i & 2 else mn[1],
        mx[2] if i & 1 else mn[2],
    ]


class Culler:
    def __init__(self, tiles):
        self.tiles = tiles  # list of (minAabb[3], maxAabb[3])
        self.depth = [INF] * (W * H)

    def project_tile(self, ti, vp):
        mn, mx = self.tiles[ti]
        corners = [corner_of(mn, mx, i) for i in range(8)]
        sx, sy, sz = [0.0] * 8, [0.0] * 8, [0.0] * 8
        zmin, zmax = INF, -INF
        minx, miny, maxx, maxy = INF, INF, -INF, -INF
        for i, p in enumerate(corners):
            # clip = vp * (p,1); column-major vp[col][row]
            cx = sum(vp[c][0] * p[c] for c in range(3)) + vp[3][0]
            cy = sum(vp[c][1] * p[c] for c in range(3)) + vp[3][1]
            cz = sum(vp[c][2] * p[c] for c in range(3)) + vp[3][2]
            cw = sum(vp[c][3] * p[c] for c in range(3)) + vp[3][3]
            if cw <= 0.0:
                return None
            iw = 1.0 / cw
            ndcx, ndcy, ndcz = cx * iw, cy * iw, cz * iw
            sx[i] = (ndcx * 0.5 + 0.5) * W
            sy[i] = (0.5 - ndcy * 0.5) * H
            sz[i] = ndcz
            zmin = min(zmin, ndcz)
            zmax = max(zmax, ndcz)
            minx = min(minx, sx[i])
            miny = min(miny, sy[i])
            maxx = max(maxx, sx[i])
            maxy = max(maxy, sy[i])
        bminx = max(0, math.floor(minx))
        bminy = max(0, math.floor(miny))
        bmaxx = min(W - 1, math.ceil(maxx))
        bmaxy = min(H - 1, math.ceil(maxy))
        onscreen = bminx <= bmaxx and bminy <= bmaxy
        return (sx, sy, sz, zmin, zmax, bminx, bminy, bmaxx, bmaxy, onscreen)

    def rasterize(self, pr, write):
        sx, sy, sz, _, _, minx, miny, maxx, maxy, _ = pr
        if minx > maxx or miny > maxy:
            return 0
        visible = 0
        for face in KFACES:
            for t in (0, 1):
                ia = face[0]
                ib = face[1] if t == 0 else face[2]
                ic = face[2] if t == 0 else face[3]
                ax, ay, bx, by, cx, cy = sx[ia], sy[ia], sx[ib], sy[ib], sx[ic], sy[ic]
                area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
                if abs(area) < 1e-6:
                    continue
                if area < 0.0:
                    bx, cx = cx, bx
                    by, cy = cy, by
                    area = -area
                tzmin = min(sz[ia], sz[ib], sz[ic])
                tzmax = max(sz[ia], sz[ib], sz[ic])
                e0dx, e0dy = ay - by, bx - ax
                e1dx, e1dy = by - cy, cx - bx
                e2dx, e2dy = cy - ay, ax - cx
                startx = max(minx, math.floor(min(ax, bx, cx)) - 1)
                endx = min(maxx, math.ceil(max(ax, bx, cx)) + 1)
                starty = max(miny, math.floor(min(ay, by, cy)) - 1)
                endy = min(maxy, math.ceil(max(ay, by, cy)) + 1)
                inflate = (abs(e0dx) + abs(e0dy) + abs(e1dx) + abs(e1dy)
                           + abs(e2dx) + abs(e2dy)) * 0.5
                px0, py0 = startx + 0.5, starty + 0.5
                e0row = e0dx * (px0 - ax) + e0dy * (py0 - ay)
                e1row = e1dx * (px0 - bx) + e1dy * (py0 - by)
                e2row = e2dx * (px0 - cx) + e2dy * (py0 - cy)
                for y in range(starty, endy + 1):
                    e0, e1, e2 = e0row, e1row, e2row
                    di = y * W + startx
                    for x in range(startx, endx + 1):
                        if e0 >= -inflate and e1 >= -inflate and e2 >= -inflate:
                            d = self.depth[di]
                            if tzmin < d:
                                visible += 1
                                if write and (d == INF or tzmax > d):
                                    self.depth[di] = tzmax
                        e0 += e0dx
                        e1 += e1dx
                        e2 += e2dx
                        di += 1
                    e0row += e0dy
                    e1row += e1dy
                    e2row += e2dy
        return visible

    def compute(self, vp, frustum, eye):
        n = len(self.tiles)
        order = sorted(range(n), key=lambda t: sum(
            ((self.tiles[t][0][c] + self.tiles[t][1][c]) * 0.5 - eye[c]) ** 2
            for c in range(3)))
        for i in range(len(self.depth)):
            self.depth[i] = INF
        visible_tiles = 0
        for t in order:
            mn, mx = self.tiles[t]
            vis = True
            for pl in frustum:
                pv = [mx[c] if pl[c] >= 0.0 else mn[c] for c in range(3)]
                if pl[0] * pv[0] + pl[1] * pv[1] + pl[2] * pv[2] + pl[3] < 0.0:
                    vis = False
                    break
            if vis:
                pr = self.project_tile(t, vp)
                if pr and pr[9]:
                    if self.rasterize(pr, write=True) == 0:
                        vis = False
            if vis:
                visible_tiles += 1
        return visible_tiles


def main():
    # Scene: two 20-unit boxes on the x axis, camera at x=-50 looking +x.
    tiles = [
        ([-10, -10, -10], [10, 10, 10]),     # front box (near camera)
        ([30, -10, -10], [50, 10, 10]),      # back box, fully behind front
    ]
    eye = [-50.0, 0.0, 0.0]
    view = look_at_rh(eye, [0.0, 0.0, 0.0], [0.0, 0.0, 1.0])
    proj = perspective_zo(0.9, W / H, 0.1, 500.0)
    vp = mul(proj, view)
    frustum = build_frustum(vp)

    c = Culler(tiles)
    vis = c.compute(vp, frustum, eye)
    written = sum(1 for d in c.depth if d < INF)
    print(f"visible tiles: {vis}/2 (expect 1: front visible, back occluded)")
    print(f"depth pixels written: {written}/{W*H}")
    # Extra: project both boxes to check the screen geometry sanity.
    for ti in range(2):
        pr = c.project_tile(ti, vp)
        if pr:
            print(f"tile {ti}: screen bbox x[{pr[5]}..{pr[7]}] y[{pr[6]}..{pr[8]}] "
                  f"z=[{pr[3]:.3f}..{pr[4]:.3f}] onscreen={pr[9]}")
        else:
            print(f"tile {ti}: has corner behind near plane")


if __name__ == "__main__":
    main()
