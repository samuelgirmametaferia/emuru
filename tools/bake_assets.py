#!/usr/bin/env python3
"""Bakes desktop assets: wallpaper and cursor atlas.

Image files are "EIMG" + u32 width + u32 height + BGRA8 pixels (top-down).
The cursor atlas is an image of 8 cells (32x32 each) laid out horizontally,
followed by 8 (hot_x, hot_y) u8 pairs.
"""
import math
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter


def save_image(path, rgba):
    height, width, _ = rgba.shape
    bgra = rgba[:, :, [2, 1, 0, 3]].astype(np.uint8)
    with open(path, "wb") as handle:
        handle.write(b"EIMG" + struct.pack("<II", width, height))
        handle.write(bgra.tobytes())


def cursor_cells(fill=(255, 255, 255, 255), ink=(18, 20, 24, 255), accent=(88, 166, 255, 255)):
    """Arrow, I-beam, horizontal/vertical/diagonal resize, hand, busy.

    Each cell is drawn at 8x, outlined with `ink`, filled with `fill`, given a
    soft drop shadow, and downsampled with Lanczos so edges are antialiased at
    1x. Geometry follows modern cursor themes: a 20 px arrow with a rounded
    tail, a thin I-beam with serifs, slim double arrows.
    """
    size, scale = 32, 8
    cells, hotspots = [], []
    S = lambda pts: [(x * scale, y * scale) for x, y in pts]

    def layer():
        image = Image.new("RGBA", (size * scale, size * scale), (0, 0, 0, 0))
        return image, ImageDraw.Draw(image)

    def finish(shape_fn, hot, shadow=True):
        base, draw = layer()
        shape_fn(draw)
        if shadow:
            alpha = base.split()[3].point(lambda a: 255 if a > 0 else 0)
            sh = Image.new("RGBA", base.size, (0, 0, 0, 0))
            sh.putalpha(alpha.point(lambda a: int(a * 0.38)))
            sh = sh.filter(ImageFilter.GaussianBlur(1.6 * scale))
            moved = Image.new("RGBA", base.size, (0, 0, 0, 0))
            moved.paste(sh, (int(0.6 * scale), int(1.4 * scale)))
            moved.alpha_composite(base)
            base = moved
        image = base.resize((size, size), Image.LANCZOS)
        cells.append(np.array(image))
        hotspots.append(hot)

    def outline_poly(draw, pts, width=1.5):
        draw.polygon(S(pts), fill=ink)
        # Inset fill: shrink each vertex towards the polygon's centroid by the
        # stroke width measured along the vertex bisector (good for convex-ish shapes).
        n = len(pts)
        inner = []
        for i in range(n):
            px, py = pts[i]
            ax, ay = pts[i - 1]
            bx, by = pts[(i + 1) % n]
            def norm(dx, dy):
                l = math.hypot(dx, dy) or 1
                return dx / l, dy / l
            e1 = norm(px - ax, py - ay)
            e2 = norm(bx - px, by - py)
            n1 = (-e1[1], e1[0])
            n2 = (-e2[1], e2[0])
            bxn, byn = norm(n1[0] + n2[0], n1[1] + n2[1])
            cos_half = max(0.35, bxn * n1[0] + byn * n1[1])
            d = width / cos_half
            inner.append((px - bxn * d, py - byn * d))
        draw.polygon(S(inner), fill=fill)

    # Arrow: tip at (3,2); polygon is clockwise so the bisector points inward.
    arrow = [(3, 2), (3, 22.0), (7.9, 17.4), (11.4, 25.2), (15.0, 23.7), (11.6, 16.2), (18.2, 16.2)]
    finish(lambda d: outline_poly(d, arrow, 1.1), (3, 2))

    # I-beam with serifs.
    def ibeam(d):
        for color, g in ((ink, 1.2), (fill, 0)):
            d.rounded_rectangle(S([(15.2 - g, 7 - g), (16.8 + g, 25 + g)]), radius=0.8 * scale, fill=color)
            d.rounded_rectangle(S([(11.5 - g, 5.2 - g), (20.5 + g, 7.0 + g)]), radius=0.9 * scale, fill=color)
            d.rounded_rectangle(S([(11.5 - g, 25.0 - g), (20.5 + g, 26.8 + g)]), radius=0.9 * scale, fill=color)
    finish(ibeam, (16, 16))

    def double_arrow(angle_deg):
        poly = [(-11, 0), (-6, -5), (-6, -1.6), (6, -1.6), (6, -5), (11, 0), (6, 5), (6, 1.6), (-6, 1.6), (-6, 5)]
        a = math.radians(angle_deg)
        def tr(points, grow=0.0):
            out = []
            for px, py in points:
                n = math.hypot(px, py) or 1
                px, py = px + grow * px / n, py + grow * py / n
                out.append((px * math.cos(a) - py * math.sin(a) + 16, px * math.sin(a) + py * math.cos(a) + 16))
            return out
        def shape(d):
            d.polygon(S(tr(poly, 1.5)), fill=ink)
            d.polygon(S(tr(poly)), fill=fill)
        finish(shape, (16, 16))

    double_arrow(0)
    double_arrow(90)
    double_arrow(45)
    double_arrow(-45)

    # Hand: index finger up, three folded fingers, thumb, palm.
    def hand(d):
        for color, g in ((ink, 1.3), (fill, 0)):
            d.rounded_rectangle(S([(10.5 - g, 2.5 - g), (14.0 + g, 17 + g)]), radius=1.75 * scale, fill=color)
            for i, top in enumerate((10.5, 11.5, 13.0)):
                x0 = 14.0 + i * 3.2
                d.rounded_rectangle(S([(x0 - g, top - g), (x0 + 3.2 + g, 19 + g)]), radius=1.6 * scale, fill=color)
            d.rounded_rectangle(S([(6.0 - g, 14.0 - g), (11.5 + g, 18.0 + g)]), radius=2.0 * scale, fill=color)
            d.rounded_rectangle(S([(8.0 - g, 15.0 - g), (23.6 + g, 27.5 + g)]), radius=5.0 * scale, fill=color)
    finish(hand, (12, 3))

    # Busy: a ring with an accent arc.
    def busy(d):
        d.ellipse(S([(6, 6), (26, 26)]), outline=ink, width=int(4.2 * scale))
        d.ellipse(S([(7, 7), (25, 25)]), outline=fill, width=int(2.2 * scale))
        d.arc(S([(7, 7), (25, 25)]), -90, 120, fill=accent, width=int(2.2 * scale))
    finish(busy, (16, 16))

    atlas = np.concatenate(cells, axis=1).astype(np.float32)
    return atlas, hotspots


def write_cursors(path, atlas, hotspots):
    save_image(path, atlas)
    with open(path, "ab") as handle:
        for hx, hy in hotspots:
            handle.write(struct.pack("<BB", hx, hy))


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    atlas, hotspots = cursor_cells()
    write_cursors(os.path.join(out, "cursors.img"), atlas, hotspots)
    atlas, hotspots = cursor_cells(fill=(20, 22, 26, 255), ink=(250, 250, 250, 255))
    write_cursors(os.path.join(out, "cursors-dark.img"), atlas, hotspots)
    print("assets baked")


if __name__ == "__main__":
    main()
