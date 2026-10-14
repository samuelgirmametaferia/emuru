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


def cursor_cells():
    """Arrow, I-beam, horizontal/vertical/diagonal resize, hand, busy."""
    size = 32
    scale = 4
    cells, hotspots = [], []

    def canvas():
        image = Image.new("RGBA", (size * scale, size * scale), (0, 0, 0, 0))
        return image, ImageDraw.Draw(image)

    def finish(image, hot):
        image = image.resize((size, size), Image.LANCZOS)
        cells.append(np.array(image))
        hotspots.append(hot)

    def stroked(draw, points, width=6):
        pts = [(px * scale, py * scale) for px, py in points]
        draw.polygon(pts, fill=(0, 0, 0, 255))
        # inner white by shrinking towards centroid
        cx = sum(p[0] for p in pts) / len(pts)
        cy = sum(p[1] for p in pts) / len(pts)

    # Arrow (classic Windows shape).
    image, draw = canvas()
    arrow = [(1, 1), (1, 22), (6, 17), (10, 26), (13, 25), (9, 16), (16, 16)]
    draw.polygon([(x * scale, y * scale) for x, y in arrow], fill=(0, 0, 0, 255))
    inner = [(2.5, 4.5), (2.5, 19), (6.5, 15), (10.6, 24.0), (11.6, 23.6), (7.6, 14.6), (13, 14.6)]
    draw.polygon([(x * scale, y * scale) for x, y in inner], fill=(255, 255, 255, 255))
    finish(image, (1, 1))

    # I-beam.
    image, draw = canvas()
    for color, grow in (((255, 255, 255, 255), 1.4), ((0, 0, 0, 255), 0)):
        g = grow
        draw.rectangle([(15 - g) * scale, (6 - g) * scale, (17 + g) * scale, (26 + g) * scale], fill=color)
        draw.rectangle([(11 - g) * scale, (5 - g) * scale, (21 + g) * scale, (7 + g) * scale], fill=color)
        draw.rectangle([(11 - g) * scale, (25 - g) * scale, (21 + g) * scale, (27 + g) * scale], fill=color)
    finish(image, (16, 16))

    def double_arrow(angle_deg):
        image, draw = canvas()
        poly = [(-13, 0), (-7, -6), (-7, -2.2), (7, -2.2), (7, -6), (13, 0), (7, 6), (7, 2.2), (-7, 2.2), (-7, 6)]
        a = math.radians(angle_deg)
        def tr(points, grow=0.0):
            out = []
            for px, py in points:
                n = math.hypot(px, py) or 1
                px, py = px + grow * px / n, py + grow * py / n
                rx = px * math.cos(a) - py * math.sin(a) + 16
                ry = px * math.sin(a) + py * math.cos(a) + 16
                out.append((rx * scale, ry * scale))
            return out
        draw.polygon(tr(poly, 1.6), fill=(255, 255, 255, 255))
        draw.polygon(tr(poly), fill=(0, 0, 0, 255))
        finish(image, (16, 16))

    double_arrow(0)    # resize west-east
    double_arrow(90)   # resize north-south
    double_arrow(45)   # resize nw-se
    double_arrow(-45)  # resize ne-sw

    # Hand (pointer): rounded finger + palm.
    image, draw = canvas()
    for color, g in (((0, 0, 0, 255), 1.2), ((255, 255, 255, 255), 0)):
        draw.rounded_rectangle([(10 - g) * scale, (2 - g) * scale, (14 + g) * scale, (18 + g) * scale], radius=2 * scale, fill=color)
        draw.rounded_rectangle([(7 - g) * scale, (13 - g) * scale, (25 + g) * scale, (29 + g) * scale], radius=5 * scale, fill=color)
    finish(image, (12, 2))

    # Busy ring.
    image, draw = canvas()
    draw.ellipse([4 * scale, 4 * scale, 28 * scale, 28 * scale], outline=(0, 0, 0, 255), width=5 * scale)
    draw.arc([5 * scale, 5 * scale, 27 * scale, 27 * scale], 0, 270, fill=(0, 120, 215, 255), width=3 * scale)
    finish(image, (16, 16))

    atlas = np.concatenate(cells, axis=1).astype(np.float32)
    return atlas, hotspots


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    atlas, hotspots = cursor_cells()
    path = os.path.join(out, "cursors.img")
    save_image(path, atlas)
    with open(path, "ab") as handle:
        for hx, hy in hotspots:
            handle.write(struct.pack("<BB", hx, hy))
    print("assets baked")


if __name__ == "__main__":
    main()
