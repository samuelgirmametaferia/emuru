#!/usr/bin/env python3
"""Bakes 3D models for the Emuru desktop apps.

harvard.mesh — the Harvard crest as real geometry: a bevelled crimson shield,
three open books with gilt covers and ivory pages, and extruded serif letters
reading VE · RI · TAS.

Mesh format (little endian):
  "EMSH" u32 vertex_count u32 index_count u32 group_count
  groups  : group_count x {u32 material, u32 first_index, u32 index_count}
  vertices: {f32 px py pz, f32 nx ny nz, u8 r g b a}   (28 bytes)
  indices : u32
Materials: 0 crimson enamel, 1 ivory paper, 2 gilt, 3 ink, 4 dark crimson rim.
"""
import math
import os
import struct
import sys

from fontTools.pens.basePen import BasePen
from fontTools.ttLib import TTFont

import fontdir

SERIF = fontdir.find("LiberationSerif-Bold.ttf")
if not SERIF:   # hosts without Liberation: the tree's own serif
    SERIF = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "assets", "fonts", "InstrumentSerif-Regular.ttf")

CRIMSON = (165, 28, 48, 255)
CRIMSON_RIM = (96, 12, 26, 255)
IVORY = (246, 242, 230, 255)
PAGE_EDGE = (214, 204, 182, 255)
GILT = (212, 172, 74, 255)
INK = (24, 22, 26, 255)


# --------------------------------------------------------------------------
# 2D polygon helpers
# --------------------------------------------------------------------------
def area(poly):
    return 0.5 * sum(poly[i][0] * poly[(i + 1) % len(poly)][1] - poly[(i + 1) % len(poly)][0] * poly[i][1]
                     for i in range(len(poly)))


def cleanup(poly, eps=1e-6):
    out = []
    for p in poly:
        if not out or (abs(p[0] - out[-1][0]) > eps or abs(p[1] - out[-1][1]) > eps):
            out.append(p)
    if len(out) > 1 and abs(out[0][0] - out[-1][0]) < eps and abs(out[0][1] - out[-1][1]) < eps:
        out.pop()
    # drop collinear points
    changed = True
    while changed and len(out) > 3:
        changed = False
        for i in range(len(out)):
            a, b, c = out[i - 1], out[i], out[(i + 1) % len(out)]
            cross = (b[0] - a[0]) * (c[1] - b[1]) - (b[1] - a[1]) * (c[0] - b[0])
            if abs(cross) < 1e-9:
                out.pop(i)
                changed = True
                break
    return out


def point_in_triangle(p, a, b, c):
    def sign(p1, p2, p3):
        return (p1[0] - p3[0]) * (p2[1] - p3[1]) - (p2[0] - p3[0]) * (p1[1] - p3[1])
    d1, d2, d3 = sign(p, a, b), sign(p, b, c), sign(p, c, a)
    neg = d1 < -1e-12 or d2 < -1e-12 or d3 < -1e-12
    pos = d1 > 1e-12 or d2 > 1e-12 or d3 > 1e-12
    return not (neg and pos)


def segments_intersect(p1, p2, p3, p4):
    def orient(a, b, c):
        v = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
        return 0 if abs(v) < 1e-12 else (1 if v > 0 else -1)
    o1, o2, o3, o4 = orient(p1, p2, p3), orient(p1, p2, p4), orient(p3, p4, p1), orient(p3, p4, p2)
    return o1 * o2 < 0 and o3 * o4 < 0


def merge_holes(outer, holes):
    """Bridges each hole into the outer ring (outer CCW, holes CW)."""
    poly = list(outer)
    for hole in sorted(holes, key=lambda h: -max(p[0] for p in h)):
        hi = max(range(len(hole)), key=lambda i: hole[i][0])
        m = hole[hi]
        edges = [(poly[i], poly[(i + 1) % len(poly)]) for i in range(len(poly))]
        hole_edges = [(hole[i], hole[(i + 1) % len(hole)]) for i in range(len(hole))]
        best, best_d = None, float("inf")
        for pi, p in enumerate(poly):
            d = (p[0] - m[0]) ** 2 + (p[1] - m[1]) ** 2
            if d >= best_d:
                continue
            blocked = False
            for a, b in edges + hole_edges:
                if a is p or b is p or a is m or b is m or a == p or b == p or a == m or b == m:
                    continue
                if segments_intersect(m, p, a, b):
                    blocked = True
                    break
            if not blocked:
                best, best_d = pi, d
        if best is None:
            best = min(range(len(poly)), key=lambda i: (poly[i][0] - m[0]) ** 2 + (poly[i][1] - m[1]) ** 2)
        rotated = hole[hi:] + hole[:hi]
        poly = poly[:best + 1] + rotated + [rotated[0], poly[best]] + poly[best + 1:]
    return poly


def triangulate(poly):
    """Ear clipping on a CCW simple polygon (may contain bridge seams)."""
    idx = list(range(len(poly)))
    tris = []
    guard = 0
    while len(idx) > 3 and guard < 100000:
        guard += 1
        found = False
        for k in range(len(idx)):
            i0, i1, i2 = idx[k - 1], idx[k], idx[(k + 1) % len(idx)]
            a, b, c = poly[i0], poly[i1], poly[i2]
            cross = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
            if cross <= 1e-12:
                continue
            inside = False
            for j in idx:
                if j in (i0, i1, i2):
                    continue
                p = poly[j]
                if p == a or p == b or p == c:
                    continue
                if point_in_triangle(p, a, b, c):
                    inside = True
                    break
            if inside:
                continue
            tris.append((i0, i1, i2))
            idx.pop(k)
            found = True
            break
        if not found:
            # Degenerate remainder: fan it.
            for k in range(1, len(idx) - 1):
                tris.append((idx[0], idx[k], idx[k + 1]))
            idx = []
            break
    if len(idx) == 3:
        tris.append(tuple(idx))
    return tris


# --------------------------------------------------------------------------
# Mesh builder
# --------------------------------------------------------------------------
class Mesh:
    def __init__(self):
        self.vertices = []
        self.groups = {}  # material -> list of indices

    def vertex(self, p, n, color):
        self.vertices.append((p, n, color))
        return len(self.vertices) - 1

    def tri(self, material, a, b, c):
        self.groups.setdefault(material, []).extend((a, b, c))

    def validate(self, tolerance=0.002):
        """Every triangle's winding must agree with its vertex normals, or the
        GPU's back-face culling hides it (a shield rim vanished this way)."""
        bad = 0
        total = 0
        for ids in self.groups.values():
            for i in range(0, len(ids), 3):
                (pa, na, _), (pb, nb, _), (pc, nc, _) = (self.vertices[j] for j in ids[i:i + 3])
                u = [pb[k] - pa[k] for k in range(3)]
                v = [pc[k] - pa[k] for k in range(3)]
                g = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0])
                if sum(c * c for c in g) < 1e-14:
                    continue
                total += 1
                if sum(g[k] * (na[k] + nb[k] + nc[k]) for k in range(3)) < 0:
                    bad += 1
        if bad > tolerance * total:
            raise SystemExit(f"mesh validation failed: {bad}/{total} triangles wound against their normals")

    def write(self, path):
        self.validate()
        indices, groups = [], []
        for material in sorted(self.groups):
            ids = self.groups[material]
            groups.append((material, len(indices), len(ids)))
            indices.extend(ids)
        with open(path, "wb") as handle:
            handle.write(b"EMSH" + struct.pack("<III", len(self.vertices), len(indices), len(groups)))
            for g in groups:
                handle.write(struct.pack("<III", *g))
            for p, n, c in self.vertices:
                handle.write(struct.pack("<6f4B", *p, *n, *c))
            handle.write(struct.pack(f"<{len(indices)}I", *indices))
        return len(self.vertices), len(indices)


def normalize(v):
    length = math.sqrt(sum(c * c for c in v)) or 1.0
    return tuple(c / length for c in v)


def transform(matrix, p):
    return tuple(sum(matrix[r][c] * (p[c] if c < 3 else 1.0) for c in range(4)) for r in range(3))


def transform_normal(matrix, n):
    return normalize(tuple(sum(matrix[r][c] * n[c] for c in range(3)) for r in range(3)))


def matmul(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def translate(x, y, z):
    return [[1, 0, 0, x], [0, 1, 0, y], [0, 0, 1, z], [0, 0, 0, 1]]


def rotate_y(angle):
    c, s = math.cos(angle), math.sin(angle)
    return [[c, 0, s, 0], [0, 1, 0, 0], [-s, 0, c, 0], [0, 0, 0, 1]]


def scale(sx, sy, sz):
    return [[sx, 0, 0, 0], [0, sy, 0, 0], [0, 0, sz, 0], [0, 0, 0, 1]]


IDENTITY = [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]


def extrude(mesh, material, rings, z0, z1, color, matrix=IDENTITY, side_material=None,
            side_color=None, smooth_angle=35.0, back=True, front=True):
    """Extrudes polygon rings (outer CCW + holes CW) between z0 (back) and z1 (front)."""
    side_material = material if side_material is None else side_material
    side_color = color if side_color is None else side_color
    outer = [r for r in rings if area(r) > 0]
    holes = [r for r in rings if area(r) < 0]
    # Front and back caps (each outer with the holes it contains).
    for o in (outer if (front or back) else []):
        contained = [h for h in holes if any(point_in_polygon(h[0], o) for _ in [0])]
        merged = merge_holes(o, contained)
        tris = triangulate(merged)
        if front:
            fv = [mesh.vertex(transform(matrix, (p[0], p[1], z1)), transform_normal(matrix, (0, 0, 1)), color)
                  for p in merged]
            for a, b, c in tris:
                mesh.tri(material, fv[a], fv[b], fv[c])
        if back:
            rear = [mesh.vertex(transform(matrix, (p[0], p[1], z0)), transform_normal(matrix, (0, 0, -1)), side_color)
                    for p in merged]
            for a, b, c in tris:
                mesh.tri(side_material, rear[a], rear[c], rear[b])
    # Side walls with smoothing across shallow corners.
    cos_limit = math.cos(math.radians(smooth_angle))
    for ring in rings:
        n = len(ring)
        edge_normals = []
        for i in range(n):
            a, b = ring[i], ring[(i + 1) % n]
            dx, dy = b[0] - a[0], b[1] - a[1]
            edge_normals.append(normalize((dy, -dx, 0.0)))
        for i in range(n):
            a, b = ring[i], ring[(i + 1) % n]
            en = edge_normals[i]
            prev_n, next_n = edge_normals[i - 1], edge_normals[(i + 1) % n]
            na = normalize(tuple(en[k] + prev_n[k] for k in range(3))) if sum(en[k] * prev_n[k] for k in range(3)) > cos_limit else en
            nb = normalize(tuple(en[k] + next_n[k] for k in range(3))) if sum(en[k] * next_n[k] for k in range(3)) > cos_limit else en
            v0 = mesh.vertex(transform(matrix, (a[0], a[1], z0)), transform_normal(matrix, na), side_color)
            v1 = mesh.vertex(transform(matrix, (b[0], b[1], z0)), transform_normal(matrix, nb), side_color)
            v2 = mesh.vertex(transform(matrix, (b[0], b[1], z1)), transform_normal(matrix, nb), side_color)
            v3 = mesh.vertex(transform(matrix, (a[0], a[1], z1)), transform_normal(matrix, na), side_color)
            mesh.tri(side_material, v0, v1, v2)
            mesh.tri(side_material, v0, v2, v3)


def point_in_polygon(p, poly):
    x, y = p
    inside = False
    for i in range(len(poly)):
        a, b = poly[i], poly[i - 1]
        if (a[1] > y) != (b[1] > y):
            t = (y - a[1]) / (b[1] - a[1])
            if x < a[0] + t * (b[0] - a[0]):
                inside = not inside
    return inside


def box(mesh, material, x0, y0, x1, y1, z0, z1, color, matrix=IDENTITY, side_color=None):
    ring = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    extrude(mesh, material, [ring], z0, z1, color, matrix, side_color=side_color, smooth_angle=0)


# --------------------------------------------------------------------------
# Glyph outlines
# --------------------------------------------------------------------------
class FlattenPen(BasePen):
    def __init__(self, glyphset, steps=4):
        super().__init__(glyphset)
        self.contours, self.current, self.steps = [], [], steps

    def _moveTo(self, p):
        self.current = [p]

    def _lineTo(self, p):
        self.current.append(p)

    def _curveToOne(self, p1, p2, p3):
        p0 = self.current[-1]
        for i in range(1, self.steps + 1):
            t = i / self.steps
            mt = 1 - t
            self.current.append((mt ** 3 * p0[0] + 3 * mt * mt * t * p1[0] + 3 * mt * t * t * p2[0] + t ** 3 * p3[0],
                                 mt ** 3 * p0[1] + 3 * mt * mt * t * p1[1] + 3 * mt * t * t * p2[1] + t ** 3 * p3[1]))

    def _qCurveToOne(self, p1, p2):
        p0 = self.current[-1]
        for i in range(1, self.steps + 1):
            t = i / self.steps
            mt = 1 - t
            self.current.append((mt * mt * p0[0] + 2 * mt * t * p1[0] + t * t * p2[0],
                                 mt * mt * p0[1] + 2 * mt * t * p1[1] + t * t * p2[1]))

    def _closePath(self):
        if len(self.current) > 2:
            self.contours.append(self.current)
        self.current = []

    _endPath = _closePath


class Glyphs:
    def __init__(self, path):
        self.font = TTFont(path)
        self.glyphset = self.font.getGlyphSet()
        self.cmap = self.font.getBestCmap()
        self.units = self.font["head"].unitsPerEm

    def outline(self, char, height):
        """Contours for `char` scaled so the cap height equals `height`."""
        name = self.cmap[ord(char)]
        pen = FlattenPen(self.glyphset)
        self.glyphset[name].draw(pen)
        cap = self.font["OS/2"].sCapHeight or self.units * 0.66
        s = height / cap
        rings = [cleanup([(x * s, y * s) for x, y in contour]) for contour in pen.contours]
        rings = [r for r in rings if len(r) >= 3]
        # TrueType outer contours are clockwise; make outers CCW.
        rings = [list(reversed(r)) for r in rings]
        advance = self.glyphset[name].width * s
        return rings, advance


def text_rings(glyphs, text, height, tracking=0.08):
    rings, x = [], 0.0
    placed = []
    for ch in text:
        contours, advance = glyphs.outline(ch, height)
        placed.append((contours, x))
        x += advance + tracking * height
    width = x - tracking * height
    for contours, offset in placed:
        for ring in contours:
            rings.append([(px + offset - width / 2, py - height / 2) for px, py in ring])
    return rings


# --------------------------------------------------------------------------
# Crest
# --------------------------------------------------------------------------
def shield_outline(width=2.0, height=2.36, segments=48):
    """Heater shield: square shoulders, straight flanks, ogival point."""
    hw = width / 2
    top = height * 0.5
    shoulder = top - height * 0.08
    flank_end = top - height * 0.48
    bottom = -height * 0.5
    points = [(-hw, top), (hw, top)]
    points.append((hw, shoulder))
    # Right flank curving to the point.
    for i in range(1, segments + 1):
        t = i / segments
        angle = t * math.pi / 2
        x = hw * math.cos(angle) ** 1.35
        y = flank_end - (flank_end - bottom) * math.sin(angle) ** 1.6
        if t < 1:
            points.append((x, min(y, shoulder)))
    points.append((0, bottom))
    left = [(-x, y) for x, y in reversed(points[2:-1])]
    ring = points + left
    ring = cleanup(ring)
    if area(ring) < 0:
        ring.reverse()
    return ring


def inset(ring, distance):
    """Offsets a convex-ish ring inward along averaged vertex normals."""
    n = len(ring)
    out = []
    for i in range(n):
        a, b, c = ring[i - 1], ring[i], ring[(i + 1) % n]
        e0 = normalize((b[1] - a[1], -(b[0] - a[0]), 0))
        e1 = normalize((c[1] - b[1], -(c[0] - b[0]), 0))
        nx, ny = e0[0] + e1[0], e0[1] + e1[1]
        length = math.hypot(nx, ny) or 1
        nx, ny = nx / length, ny / length
        dot = max(0.35, e0[0] * nx + e0[1] * ny)
        out.append((b[0] - nx * distance / dot, b[1] - ny * distance / dot))
    return out


def bevel(mesh, material, outer, inner, z_outer, z_inner, color, facing=1):
    """Chamfer band between an outer ring at z_outer and an inner ring at z_inner."""
    n = len(outer)
    for i in range(n):
        j = (i + 1) % n
        a0, a1 = outer[i], outer[j]
        b0, b1 = inner[i], inner[j]
        p = [(a0[0], a0[1], z_outer), (a1[0], a1[1], z_outer), (b1[0], b1[1], z_inner), (b0[0], b0[1], z_inner)]
        u = [p[1][k] - p[0][k] for k in range(3)]
        v = [p[3][k] - p[0][k] for k in range(3)]
        normal = normalize((u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]))
        flipped = normal[2] * facing < 0
        if flipped:
            normal = tuple(-c for c in normal)
        ids = [mesh.vertex(q, normal, color) for q in p]
        # Winding must agree with the normal: the renderer culls back faces,
        # and a flipped normal alone left every back-facing bevel invisible.
        if flipped:
            mesh.tri(material, ids[0], ids[2], ids[1])
            mesh.tri(material, ids[0], ids[3], ids[2])
        else:
            mesh.tri(material, ids[0], ids[1], ids[2])
            mesh.tri(material, ids[0], ids[2], ids[3])


def open_book(mesh, glyphs, center, left_text, right_text, page_w=0.37, page_h=0.47, tilt=0.14):
    cx, cy, cz = center
    base = translate(cx, cy, cz)
    for side, text in ((-1, left_text), (1, right_text)):
        # Each half pivots on the spine so the outer edge lifts towards the viewer.
        pivot = matmul(base, rotate_y(-side * tilt))
        # Gilt cover, slightly larger than the page block.
        x0, x1 = (0.0, page_w + 0.03) if side > 0 else (-(page_w + 0.03), 0.0)
        box(mesh, 2, x0, -page_h / 2 - 0.03, x1, page_h / 2 + 0.03, 0.0, 0.022, GILT, pivot)
        # Page block with darker fore-edges.
        px0, px1 = (0.008, page_w) if side > 0 else (-page_w, -0.008)
        box(mesh, 1, px0, -page_h / 2, px1, page_h / 2, 0.022, 0.060, IVORY, pivot, side_color=PAGE_EDGE)
        # Letters, printed in low relief and sized to keep a clear margin of
        # page on every side (two-letter pages get a smaller cap height).
        letter_h = 0.25 if len(text) == 1 else 0.18
        rings = text_rings(glyphs, text, letter_h, tracking=0.04)
        letters = matmul(pivot, translate(side * (page_w / 2 + 0.004), 0.0, 0.0))
        extrude(mesh, 3, rings, 0.056, 0.080, INK, letters, smooth_angle=40)
    # Spine ridge.
    box(mesh, 2, -0.012, -page_h / 2 - 0.03, 0.012, page_h / 2 + 0.03, 0.0, 0.05, GILT, base)


def circle(radius, segments=48, clockwise=False):
    pts = [(radius * math.cos(2 * math.pi * i / segments), radius * math.sin(2 * math.pi * i / segments))
           for i in range(segments)]
    return list(reversed(pts)) if clockwise else pts


def star(outer_r, inner_r, points=8):
    pts = []
    for i in range(points * 2):
        r = outer_r if i % 2 == 0 else inner_r
        a = math.pi / 2 + math.pi * i / points
        pts.append((r * math.cos(a), r * math.sin(a)))
    return pts


def harvard(path):
    mesh = Mesh()
    glyphs = Glyphs(SERIF)
    outline = shield_outline()
    depth, chamfer = 0.16, 0.05
    inner = inset(outline, chamfer)
    GILT_EDGE = (190, 148, 58, 255)
    BACK_FIELD = (118, 18, 38, 255)
    # Gilt edge band only: no hidden caps inside the body (they would show
    # through as black slits whenever a cap triangle edge sampled badly).
    # Sit the band a hair inside the rim so its top face never shares an edge
    # with the bevel (shimmering dashes at grazing angles).
    extrude(mesh, 3, [inset(outline, 0.006)], -(depth - chamfer), depth - chamfer, GILT_EDGE,
            smooth_angle=0, back=False, front=False)
    # Solid cap along the straight chief edge: seen from above it must read as
    # a lit gilt surface rather than the dark inside of the band.
    top_y = max(q[1] for q in outline)
    box(mesh, 2, -0.994, top_y - 0.014, 0.994, top_y - 0.006, -(depth - chamfer), depth - chamfer,
        GILT_EDGE, side_color=GILT_EDGE)
    # Front: bevelled rim and the enamel field.
    bevel(mesh, 4, outline, inner, depth - chamfer, depth, CRIMSON_RIM)
    field = cleanup(inner)
    tris = triangulate(field)
    ids = [mesh.vertex((p[0], p[1], depth), (0, 0, 1), CRIMSON) for p in field]
    for a, b, c in tris:
        mesh.tri(0, ids[a], ids[b], ids[c])
    # Gold inner fillet line.
    fillet_outer = inset(outline, chamfer + 0.03)
    fillet_inner = inset(outline, chamfer + 0.05)
    bevel(mesh, 2, fillet_outer, fillet_inner, depth + 0.012, depth + 0.012, GILT)
    # Back plate: mirrored bevel, deep crimson field, gilt fillet and an
    # embossed gilt device (star roundel, VERITAS, 1636).
    bevel(mesh, 4, outline, inner, -(depth - chamfer), -depth, CRIMSON_RIM, facing=-1)
    bids = [mesh.vertex((p[0], p[1], -depth), (0, 0, -1), BACK_FIELD) for p in field]
    for a, b, c in tris:
        mesh.tri(0, bids[a], bids[c], bids[b])
    bevel(mesh, 2, fillet_outer, fillet_inner, -depth - 0.012, -depth - 0.012, GILT, facing=-1)
    flip = rotate_y(math.pi)

    def on_back(y):
        return matmul(translate(0, y, 0), flip)

    z0, z1 = depth - 0.012, depth + 0.036
    emblem = on_back(0.70)
    extrude(mesh, 2, [circle(0.31), circle(0.265, clockwise=True)], z0, z1, GILT, emblem,
            smooth_angle=40, back=False)
    extrude(mesh, 2, [star(0.215, 0.085)], z0, z1 - 0.008, GILT, emblem, smooth_angle=0, back=False)
    extrude(mesh, 2, text_rings(glyphs, "VERITAS", 0.17, tracking=0.16), z0, z1, GILT, on_back(0.20),
            smooth_angle=40, back=False)
    for sx in (-1, 1):
        box(mesh, 2, sx * 0.14 if sx > 0 else -0.78, -0.012, 0.78 if sx > 0 else -0.14, 0.012, z0, z1 - 0.014,
            GILT, on_back(-0.02), side_color=GILT)
    extrude(mesh, 2, [star(0.085, 0.03, 4)], z0, z1 - 0.008, GILT, on_back(-0.02), smooth_angle=0, back=False)
    extrude(mesh, 2, text_rings(glyphs, "1636", 0.11, tracking=0.22), z0, z1, GILT, on_back(-0.24),
            smooth_angle=40, back=False)
    # Books: two in chief, one in base (VE RI / TAS).
    open_book(mesh, glyphs, (-0.44, 0.40, depth), "V", "E")
    open_book(mesh, glyphs, (0.44, 0.40, depth), "R", "I")
    open_book(mesh, glyphs, (0.0, -0.36, depth), "TA", "S")
    return mesh.write(path)


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    if not SERIF:
        print("skip harvard.mesh: LiberationSerif-Bold.ttf not found (set EMURU_FONT_DIR)")
        return
    vertices, indices = harvard(os.path.join(out, "harvard.mesh"))
    print(f"harvard.mesh: {vertices} vertices, {indices // 3} triangles")


if __name__ == "__main__":
    main()
