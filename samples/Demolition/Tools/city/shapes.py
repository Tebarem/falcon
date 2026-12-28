"""Solids, what they are cut into when they break, and glTF.

Everything is made of convex solids: a list of flat faces, each with its corners' normals and texture coordinates.
So a plane cuts any of them exactly, with a new face where it went through: how a wall comes apart into pieces that
look like that wall outside and like what it is made of inside.
"""
import json
import math

import numpy as np

UP = np.array([0.0, 1.0, 0.0])


class Face:
    __slots__ = ("p", "n", "t", "inner")

    def __init__(self, p, n, t, inner=False):
        self.p, self.n, self.t, self.inner = p, n, t, inner  # inner: against another solid, not seen until it breaks


class Solid:
    __slots__ = ("faces", "tag", "core", "shell")

    def __init__(self, faces, tag="mass", core="core", shell=False):
        self.faces, self.tag, self.core, self.shell = faces, tag, core, shell


class Look:
    """Texture coordinates on a sheet: a surface in metres, or a picture fitted to a face."""

    def __init__(self, regions):
        self.regions = regions

    def world(self, p, n, region):
        u0, v0, u1, v1 = self.regions.box(region)
        axis = int(np.argmax(np.abs(n)))
        a, b = {0: (2, 1), 1: (0, 2), 2: (0, 1)}[axis]
        quarter = region in ("wall", "trim", "core")
        span = 4.0 if quarter else 1.0
        at = np.stack([p[:, a], p[:, b]], 1).astype(float)
        # (what is larger than a region starts where the region does; still larger, it is squeezed)
        lo = at.min(0)
        base = np.floor(lo / span + 1e-4) * span if quarter else np.zeros(2)
        if quarter:
            at = at + (2.0 if a == 0 or a == 2 else 0.0) * np.array([1, 0]) + (2.0 if axis == 1 else 0.0) * np.array([0, 1])
            lo = at.min(0)
            base = np.floor(lo / span + 1e-4) * span
            over = at.max(0) - base > span + 1e-3
            base = np.where(over, np.minimum(lo, base + span), base)
            at = (at - base) / np.maximum(at.max(0) - base, span)
        else:
            size = at.max(0) - lo
            at = (at - lo) / np.maximum(size, span)
        return np.stack([u0 + (u1 - u0) * at[:, 0], v1 - (v1 - v0) * at[:, 1]], 1)

    def fit(self, p, n, region):
        u0, v0, u1, v1 = self.regions.box(region)
        axis = int(np.argmax(np.abs(n)))
        a, b = {0: (2, 1), 1: (0, 2), 2: (0, 1)}[axis]
        lo, hi = p.min(0), p.max(0)
        x = (p[:, a] - lo[a]) / max(hi[a] - lo[a], 1e-6)
        if n[axis] < 0:
            x = 1 - x
        if axis == 0:
            x = 1 - x
        y = (p[:, b] - lo[b]) / max(hi[b] - lo[b], 1e-6)
        return np.stack([u0 + (u1 - u0) * x, v1 - (v1 - v0) * y], 1)


def normal(p):
    n = np.zeros(3)
    for i in range(len(p)):
        n += np.cross(p[i], p[(i + 1) % len(p)])
    return n / max(np.linalg.norm(n), 1e-12)


class Maker:
    """Solids of one sheet, collected."""

    def __init__(self, regions):
        self.look, self.solids = Look(regions), []

    def add(self, faces, **how):
        self.solids.append(Solid(faces, **how))
        return self.solids[-1]

    def face(self, points, region, fit=False, normals=None, inner=False):
        p = np.asarray(points, float)
        n = normal(p)
        t = (self.look.fit if fit else self.look.world)(p, n, region)
        return Face(p, np.tile(n, (len(p), 1)) if normals is None else np.asarray(normals, float), t, inner)

    def box(self, lo, hi, region, bevel=0.0, front=None, tag="mass", core=None, skip=""):
        """`front`: a picture on the outer (+z) side. `skip`: sides nobody sees until it breaks (of x X y Y z Z)."""
        lo, hi = np.asarray(lo, float), np.asarray(hi, float)
        b = min(bevel, float((hi - lo).min()) * 0.45)
        faces = []
        c = [[lo[a], hi[a]] for a in range(3)]
        for axis in range(3):
            u, v = (axis + 1) % 3, (axis + 2) % 3
            for side in (0, 1):
                quad = []
                for su, sv in ((0, 0), (1, 0), (1, 1), (0, 1)):
                    q = np.zeros(3)
                    q[axis] = c[axis][side]
                    q[u] = c[u][su] + (b if su == 0 else -b)
                    q[v] = c[v][sv] + (b if sv == 0 else -b)
                    quad.append(q)
                if side == 0:
                    quad.reverse()
                name = "xyz"[axis] if side == 0 else "XYZ"[axis]
                picture = front if name == "Z" and front else None
                faces.append(self.face(quad, picture or region, fit=picture is not None, inner=name in skip))
        if b > 0:  # the edges, turned from one side to the next, and the corners
            for axis in range(3):
                u, v = (axis + 1) % 3, (axis + 2) % 3
                for su in (0, 1):
                    for sv in (0, 1):
                        pts, nrm = [], []
                        for end, first in ((0, True), (0, False), (1, False), (1, True)):
                            q, n = np.zeros(3), np.zeros(3)
                            q[axis] = c[axis][end] + (b if end == 0 else -b)
                            q[u], q[v] = c[u][su], c[v][sv]
                            if first:
                                q[v] += b if sv == 0 else -b
                                n[u] = -1 if su == 0 else 1
                            else:
                                q[u] += b if su == 0 else -b
                                n[v] = -1 if sv == 0 else 1
                            pts.append(q)
                            nrm.append(n)
                        if np.dot(normal(np.array(pts)), nrm[0] + nrm[1]) < 0:
                            pts.reverse()
                            nrm.reverse()
                        faces.append(self.face(pts, region, normals=nrm))
            for sx in (0, 1):
                for sy in (0, 1):
                    for sz in (0, 1):
                        s = (sx, sy, sz)
                        pts, nrm = [], []
                        for axis in range(3):
                            q, n = np.zeros(3), np.zeros(3)
                            for a in range(3):
                                q[a] = c[a][s[a]] + (0 if a == axis else (b if s[a] == 0 else -b))
                            n[axis] = -1 if s[axis] == 0 else 1
                            pts.append(q)
                            nrm.append(n)
                        if np.dot(normal(np.array(pts)), sum(nrm)) < 0:
                            pts.reverse()
                            nrm.reverse()
                        faces.append(self.face(pts, region, normals=nrm))
        return self.add(faces, tag=tag, core=core or region)

    def prism(self, points, axis, lo, hi, region, tag="mass", core=None, smooth=False, ends=None, fit_ends=False):
        """An outline (convex, any winding) in the two other axes, from `lo` to `hi` along `axis`."""
        u, v = (axis + 1) % 3, (axis + 2) % 3
        o = np.asarray(points, float)
        area = sum(o[i][0] * o[(i + 1) % len(o)][1] - o[(i + 1) % len(o)][0] * o[i][1] for i in range(len(o)))
        if area < 0:
            o = o[::-1]
        n = len(o)

        def at(q, a):
            r = np.zeros(3)
            r[axis], r[u], r[v] = a, q[0], q[1]
            return r
        middle = o.mean(0)
        faces = [self.face([at(q, hi) for q in o], ends or region, fit=fit_ends), self.face([at(q, lo) for q in o[::-1]], ends or region, fit=fit_ends)]
        for i in range(n):
            a, b = o[i], o[(i + 1) % n]
            nrm = None
            if smooth:
                na, nb = at((a - middle) / np.linalg.norm(a - middle), 0), at((b - middle) / np.linalg.norm(b - middle), 0)
                nrm = [na, nb, nb, na]
            faces.append(self.face([at(a, lo), at(b, lo), at(b, hi), at(a, hi)], region, normals=nrm))
        return self.add(faces, tag=tag, core=core or region)

    def cylinder(self, center, axis, radius, lo, hi, region, sides=16, **how):
        o = [(center[0] + radius * math.cos(2 * math.pi * i / sides), center[1] + radius * math.sin(2 * math.pi * i / sides)) for i in range(sides)]
        return self.prism(o, axis, lo, hi, region, smooth=True, **how)

    def bar(self, a, b, thick, region, tag="metal", core=None):
        """A square bar from one point to another."""
        a, b = np.asarray(a, float), np.asarray(b, float)
        d = (b - a) / np.linalg.norm(b - a)
        s = np.cross(d, UP if abs(d[1]) < 0.9 else np.array([1.0, 0, 0]))
        s /= np.linalg.norm(s)
        t = np.cross(s, d)
        h = thick / 2
        ring = [s * h + t * h, -s * h + t * h, -s * h - t * h, s * h - t * h]
        faces = [self.face([a + r for r in ring], region), self.face([b + r for r in ring[::-1]], region)]
        for i in range(4):
            r, q = ring[i], ring[(i + 1) % 4]
            f = self.face([a + r, b + r, b + q, a + q], region)
            if np.dot(f.n[0], r + q) < 0:
                f = self.face([a + q, b + q, b + r, a + r], region)
            faces.append(f)
        for f, way in ((faces[0], -d), (faces[1], d)):
            if np.dot(f.n[0], way) < 0:
                f.p, f.n, f.t = f.p[::-1], -f.n[::-1], f.t[::-1]
        return self.add(faces, tag=tag, core=core or region)

    def loft(self, rings, regions, tag="mass", core="core"):
        """Solids between one outline and the next (as many corners each, convex, the same winding): a car's body.
        `regions[i]`: the surface along side i, or a function of (stretch, side)."""
        rings = [np.asarray(r, float) for r in rings]
        k = len(rings[0])
        nrm = []
        for i, r in enumerate(rings):
            along = rings[min(i + 1, len(rings) - 1)] - rings[max(i - 1, 0)]
            around = np.roll(r, -1, 0) - np.roll(r, 1, 0)
            n = np.cross(around, along)
            n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-9)
            if (n * (r - r.mean(0))).sum() < 0:
                n = -n
            nrm.append(n)
        for i in range(len(rings) - 1):
            a, b, na, nb = rings[i], rings[i + 1], nrm[i], nrm[i + 1]
            faces = []
            for j in range(k):
                q = (j + 1) % k
                region = regions(i, j) if callable(regions) else regions[j]
                pts, ns = [a[j], a[q], b[q], b[j]], [na[j], na[q], nb[q], nb[j]]
                if np.dot(normal(np.array(pts)), sum(ns)) < 0:
                    pts, ns = pts[::-1], ns[::-1]
                faces.append(self.face(pts, region, normals=ns))
            for ring, way, end in ((a, a.mean(0) - b.mean(0), i == 0), (b, b.mean(0) - a.mean(0), i == len(rings) - 2)):
                pts = ring if np.dot(normal(ring), way) > 0 else ring[::-1]
                faces.append(self.face(pts, core, inner=not end))
            self.add(faces, tag=tag, core=core)


def clip(solid, point, way, look):
    """The part of a solid behind a plane (on the side `way` points away from), or None."""
    faces, cut = [], []
    for f in solid.faces:
        d = (f.p - point) @ way
        if (d <= 1e-7).all():
            faces.append(f)
            on = np.abs(d) <= 1e-7
            cut += list(f.p[on])
            continue
        if (d >= -1e-7).all():
            continue
        p, n, t = [], [], []
        for i in range(len(f.p)):
            j = (i + 1) % len(f.p)
            if d[i] <= 0:
                p.append(f.p[i]), n.append(f.n[i]), t.append(f.t[i])
            if (d[i] < 0 < d[j]) or (d[j] < 0 < d[i]):
                k = d[i] / (d[i] - d[j])
                q = f.p[i] + (f.p[j] - f.p[i]) * k
                m = f.n[i] + (f.n[j] - f.n[i]) * k
                p.append(q), n.append(m / max(np.linalg.norm(m), 1e-9)), t.append(f.t[i] + (f.t[j] - f.t[i]) * k)
                cut.append(q)
        if len(p) >= 3:
            faces.append(Face(np.array(p), np.array(n), np.array(t), f.inner))
    if not faces:
        return None
    if not solid.shell and len(cut) >= 3:
        c = np.array(cut)
        if ((np.array([v for f in solid.faces for v in f.p]) - point) @ way).max() > 1e-6:
            o = c.mean(0)
            s = np.cross(way, UP if abs(way[1]) < 0.9 else np.array([1.0, 0, 0]))
            s /= np.linalg.norm(s)
            q = np.cross(way, s)
            angle = np.arctan2((c - o) @ q, (c - o) @ s)
            ring = []
            for i in np.argsort(angle):
                if not ring or min(np.linalg.norm(c[i] - ring[-1]), np.linalg.norm(c[i] - ring[0])) > 1e-5:
                    ring.append(c[i])
            if len(ring) >= 3:
                ring = np.array(ring)
                if normal(ring) @ way < 0:
                    ring = ring[::-1]
                n = np.tile(way, (len(ring), 1))
                faces.append(Face(ring, n, look.world(ring, way, solid.core)))
    return Solid(faces, solid.tag, solid.core, solid.shell)


def overlap(a, b, n):
    """How much of two convex faces of one plane lies on each other (m2)."""
    axis = int(np.argmax(np.abs(n)))
    keep = [k for k in range(3) if k != axis]
    p, q = [list(map(tuple, f[:, keep])) for f in (a, b)]

    def area(o):
        return sum(o[i][0] * o[(i + 1) % len(o)][1] - o[(i + 1) % len(o)][0] * o[i][1] for i in range(len(o))) / 2
    if area(q) < 0:
        q.reverse()
    for i in range(len(q)):
        (x0, y0), (x1, y1) = q[i], q[(i + 1) % len(q)]
        side = [(x1 - x0) * (y - y0) - (y1 - y0) * (x - x0) for x, y in p]
        out = []
        for j in range(len(p)):
            k = (j + 1) % len(p)
            if side[j] >= 0:
                out.append(p[j])
            if side[j] * side[k] < 0:
                t = side[j] / (side[j] - side[k])
                out.append((p[j][0] + (p[k][0] - p[j][0]) * t, p[j][1] + (p[k][1] - p[j][1]) * t))
        p = out
        if len(p) < 3:
            return 0.0
    return abs(area(p)) / abs(n[axis])


def part_planes(solids, seams=(), gap=0.003):
    """Faces of different solids that lie on each other and look the same way flicker: what was added later comes
    forward a little. Not at the `seams`, (axis, place), where the next part of the city is."""
    planes = {}
    for i, solid in enumerate(solids):
        for k, f in enumerate(solid.faces):
            n = normal(f.p)
            if f.inner or np.linalg.norm(n) < 0.5 or np.abs((f.p - f.p[0]) @ n).max() > 1e-5:
                continue
            d = float(f.p[0] @ n)
            if any(abs(n[a]) > 0.999 and abs(f.p[0][a] - at) < 1e-4 for a, at in seams):
                continue
            key, layer = tuple(np.round(n, 2) + 0.0), 0
            here = [e for r in (-1, 0, 1) for e in planes.get((key, round(d / 0.002) + r), ())]
            for j, m, e, p, up in here:
                if j != i and abs(e - d) < 0.0009 and m @ n > 0.9999 and overlap(f.p, p, n) > 2e-5:
                    layer = max(layer, up + 1)
            planes.setdefault((key, round(d / 0.002)), []).append((i, n, d, f.p, layer))
            if layer:
                for g in solid.faces:
                    on = np.abs(g.p @ n - d) < 1e-6
                    if on.any():
                        g.p = g.p + on[:, None] * n * gap * layer


def bounds(solids):
    p = np.concatenate([f.p for s in solids for f in s.faces])
    return p.min(0), p.max(0)


def shatter(solids, size, look, rng, tilt=0.35, least=0.0):
    """Cut across its longest side, at an angle, again and again, until no part is longer than about `size`."""
    lo, hi = bounds(solids)
    long = hi - lo
    axis = int(np.argmax(long))
    if long[axis] <= size * rng.uniform(1.0, 1.45):
        return [solids]
    way = rng.normal(0, tilt, 3)
    way[axis] = 1
    flat = int(np.argmin(long))
    if long[flat] < 0.45:
        way[flat] *= 0.35
    way /= np.linalg.norm(way)
    point = lo + long * 0.5
    point[axis] = lo[axis] + long[axis] * rng.uniform(0.36, 0.64)
    halves = []
    for w in (way, -way):
        part = [c for c in (clip(s, point, w, look) for s in solids) if c]
        if part:
            halves.append(part)
    if len(halves) < 2:
        return [solids]
    return [p for h in halves for p in shatter(h, size, look, rng, tilt)]


class Model:
    """A glTF file of many meshes with one material."""

    def __init__(self, material, textures, mask=False):
        self.blob, self.views, self.accessors, self.meshes, self.names = bytearray(), [], [], [], []
        self.material, self.textures, self.mask = material, textures, mask

    def put(self, a, kind, target, minmax=False):
        while len(self.blob) % 4:
            self.blob.append(0)
        raw = a.tobytes()
        self.views.append({"buffer": 0, "byteOffset": len(self.blob), "byteLength": len(raw), "target": target})
        self.blob += raw
        x = {"bufferView": len(self.views) - 1, "componentType": 5126 if a.dtype == np.float32 else 5125, "count": len(a), "type": kind}
        if minmax:
            x["min"], x["max"] = [float(v) for v in a.min(0)], [float(v) for v in a.max(0)]
        self.accessors.append(x)
        return len(self.accessors) - 1

    def mesh(self, name, solids, center=(0, 0, 0), whole=False):
        p, n, t, tri = [], [], [], []
        for s in solids:
            for f in s.faces:
                if whole and f.inner:
                    continue
                base = len(p)
                p += list(f.p - center)
                n += list(f.n)
                t += list(f.t)
                tri += [(base, base + i, base + i + 1) for i in range(1, len(f.p) - 1)]
        p, n, t = (np.array(a, np.float32) for a in (p, n, t))
        self.meshes.append({"name": name, "primitives": [{"material": 0, "indices": self.put(np.array(tri, np.uint32).reshape(-1), "SCALAR", 34963),
                            "attributes": {"POSITION": self.put(p, "VEC3", 34962, True), "NORMAL": self.put(n, "VEC3", 34962), "TEXCOORD_0": self.put(t, "VEC2", 34962)}}]})
        return len(tri)

    def save(self, path):
        name = path.replace("\\", "/").split("/")[-1][:-5]
        with open(path[:-5] + ".bin", "wb") as f:
            f.write(self.blob)
        images = list(self.textures.values())
        pbr = {"baseColorTexture": {"index": images.index(self.textures["color"])}, "metallicFactor": 1 if "arm" in self.textures else 0, "roughnessFactor": 1}
        mat = {"name": self.material, "pbrMetallicRoughness": pbr}
        if "arm" in self.textures:
            pbr["metallicRoughnessTexture"] = {"index": images.index(self.textures["arm"])}
            mat["occlusionTexture"] = {"index": images.index(self.textures["arm"])}
            mat["normalTexture"] = {"index": images.index(self.textures["normal"])}
        if self.mask:
            mat.update({"alphaMode": "MASK", "alphaCutoff": 0.4, "doubleSided": True})
            pbr["roughnessFactor"] = 0.75
        out = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": list(range(len(self.meshes)))}],
               "nodes": [{"name": m["name"], "mesh": i} for i, m in enumerate(self.meshes)], "meshes": self.meshes, "materials": [mat],
               "textures": [{"source": i, "sampler": 0} for i in range(len(images))], "images": [{"uri": i} for i in images],
               "samplers": [{"wrapS": 10497, "wrapT": 10497}], "accessors": self.accessors, "bufferViews": self.views,
               "buffers": [{"uri": name + ".bin", "byteLength": len(self.blob)}]}
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            json.dump(out, f, separators=(",", ":"))
