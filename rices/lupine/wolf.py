#!/usr/bin/env python3
"""Procedural running-wolf ASCII animation.

A wolf is drawn as a vector silhouette (torso, neck, head, ears, tail and
four two-segment legs driven by a gallop cycle), rasterised at high
resolution, and converted to ASCII by area coverage. The same generator
produces the kernel boot animation and the large wallpaper wolf.

Output (text): first line "COLS ROWS FRAMES", then FRAMES blocks of ROWS
lines of COLS characters.

Usage: bake_wolf.py OUT.txt COLS ROWS FRAMES [--preview OUT.png]
"""
import math
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

W, H = 1000, 560          # vector canvas
RAMP = " .,:;ox%#@"        # light -> dense


def chaikin(points, rounds=3):
    pts = list(points)
    for _ in range(rounds):
        out = []
        for i in range(len(pts)):
            p, q = pts[i], pts[(i + 1) % len(pts)]
            out.append((0.75 * p[0] + 0.25 * q[0], 0.75 * p[1] + 0.25 * q[1]))
            out.append((0.25 * p[0] + 0.75 * q[0], 0.25 * p[1] + 0.75 * q[1]))
        pts = out
    return pts


def disc_seg(draw, a, b, w0, w1, steps=18):
    for i in range(steps + 1):
        t = i / steps
        x = a[0] + (b[0] - a[0]) * t
        y = a[1] + (b[1] - a[1]) * t
        r = (w0 + (w1 - w0) * t) / 2
        draw.ellipse([x - r, y - r, x + r, y + r], fill=255)


def polar(p, length, angle):
    """Angle from straight down; positive swings the leg forward (+x)."""
    return (p[0] + math.sin(angle) * length, p[1] + math.cos(angle) * length)


SCALE = 7.0


def S(p):
    return (p[0] * SCALE + 80, p[1] * SCALE + 20)


GROUND = 63.0            # paws stand on this line (body units)
DUTY = 0.36              # fraction of the stride a paw is planted


def ik(hip, foot, upper, lower, forward_knee):
    """Two-bone inverse kinematics: the knee lies on the side the joint bends
    to (front: forward, like a carpus folding back; hind: behind, the hock)."""
    dx, dy = foot[0] - hip[0], foot[1] - hip[1]
    d = math.hypot(dx, dy)
    d = min(max(d, abs(upper - lower) + 0.01), upper + lower - 0.01)
    a = (upper * upper - lower * lower + d * d) / (2 * d)
    h = math.sqrt(max(0.0, upper * upper - a * a))
    ux, uy = dx / d, dy / d
    mx, my = hip[0] + ux * a, hip[1] + uy * a
    # Perpendicular pointing forward (+x) when the leg hangs down.
    px, py = -uy, ux
    if px < 0:
        px, py = -px, -py
    sign = 1.0 if forward_knee else -1.0
    return (mx + sign * px * h, my + sign * py * h)


def foot_path(u, hip_x, front):
    """Paw position over one stride (u in [0,1)): planted and sweeping back
    for DUTY of it, then lifted in an arc and carried forward."""
    reach, sweep = (12.5, -9.5) if front else (9.0, -12.0)
    lift = 11.0 if front else 8.5
    if u < DUTY:
        t = u / DUTY
        return (hip_x + reach + (sweep - reach) * t, GROUND)
    t = (u - DUTY) / (1 - DUTY)
    ease = t * t * (3 - 2 * t)
    return (hip_x + sweep + (reach - sweep) * ease, GROUND - lift * math.sin(math.pi * t) ** 0.8)


def leg(draw, hip, u, front):
    upper, lower = (13.0, 14.5) if front else (14.5, 14.0)
    paw = foot_path(u % 1.0, hip[0], front)
    knee = ik(hip, paw, upper, lower, front)
    w = (9.4, 6.0, 4.4) if front else (11.5, 6.2, 4.3)
    h, k, p = S(hip), S(knee), S(paw)
    disc_seg(draw, h, k, w[0] * SCALE, w[1] * SCALE)
    disc_seg(draw, k, p, w[1] * SCALE, w[2] * SCALE)
    # Paw: flat on the ground when planted, toes pointing down mid-swing.
    planted = (u % 1.0) < DUTY
    toe = S((paw[0] + (3.4 if planted else 2.2), paw[1] + (0.2 if planted else 1.6)))
    disc_seg(draw, p, toe, w[2] * SCALE * 1.1, w[2] * 0.7 * SCALE, steps=6)


def wolf(phase):
    bob = math.sin(phase * 2 + 0.5) * 1.2
    wave = math.sin(phase * 2 - 1.0)
    # The back gathers and stretches through the stride: the rump slides.
    flex = 2.2 * math.sin(phase + 0.6)
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)

    def P(x, y):
        return S((x, y + bob))

    def cap(a, b, w0, w1, steps=16):
        disc_seg(d, P(*a), P(*b), w0 * SCALE, w1 * SCALE, steps)

    # Torso: arched back, deep chest, tucked waist.
    torso = [(30, 25), (42, 22.5), (54, 22.0), (64, 22.0), (72, 24.0), (78, 30), (78, 40),
             (71, 48.0), (62, 47.0), (52, 41.5), (42, 37.5), (34, 38.5), (28, 36.5), (25, 30)]
    # Points toward the rump follow the flex; the shoulders stay put.
    torso = [(x + flex * max(0.0, (60 - x) / 36), y) for x, y in torso]
    d.polygon(chaikin([P(*q) for q in torso], 3), fill=255)
    # Neck thrust forward level with the back, then skull, muzzle and jaw.
    cap((68, 26.5), (84, 28.5), 15, 12)
    cap((88.5, 28.5), (88.5, 28.5), 14.0, 14.0, 2)
    cap((92, 30.0), (104.5, 31.6), 8.6, 3.4)
    cap((91.5, 34.4), (101, 34.0), 5.2, 2.4)
    cap((80, 36), (73, 41), 8.5, 9.5)      # ruff under the throat
    # Two pointed ears, upright and swept slightly back.
    d.polygon([P(79.0, 26.0), P(78.0, 12.5), P(88.5, 23.0)], fill=255)
    d.polygon([P(85.0, 23.5), P(89.5, 11.5), P(95.0, 25.5)], fill=255)
    # Bushy tail: leaves the rump low, swells into a brush and flicks up at the tip.
    prev = None
    for i in range(0, 25):
        t = i / 24
        x = 26.0 - 27 * t
        y = 28.0 + 7.0 * math.sin(t * math.pi * 0.55) * (1 - 0.3 * wave) - 2.0 * t * t + wave * 4.0 * t * t
        w = 4.5 + 6.5 * math.sin(min(1.0, t * 1.2) * math.pi * 0.6) ** 1.1 * (1 - 0.75 * t ** 3)
        if prev:
            cap(prev, (x, y), prev_w, w, 4)
        prev, prev_w = (x, y), w
    # Haunch and shoulder so the limbs join the body.
    for (cxp, cyp), r in (((33.0 + flex, 34.0), 8.6), ((69.0, 38.0), 8.4)):
        px, py = P(cxp, cyp)
        d.ellipse([px - r * SCALE, py - r * SCALE, px + r * SCALE, py + r * SCALE], fill=255)
    # Rotary gallop: hind pair lands, then the fore pair, each paw a little
    # after its partner; the far legs are drawn first, behind the body edge.
    u = phase / (2 * math.pi)
    hind = (33.0 + flex, 37.0 + bob)
    fore = (68.0, 40.5 + bob)
    leg(d, (hind[0] - 1.5, hind[1]), u + 0.10, False)
    leg(d, (fore[0] - 2.0, fore[1]), u + 0.58, True)
    leg(d, hind, u + 0.0, False)
    leg(d, fore, u + 0.48, True)
    # Eye carved out of the head.
    ex, ey = P(92.4, 27.4)
    d.ellipse([ex - 8, ey - 5, ex + 8, ey + 5], fill=0)
    return img


RAMP2 = " .:-=+*#"


def shade(img):
    """Embossed lighting from a blurred silhouette height field."""
    from PIL import ImageFilter
    mask = np.asarray(img, dtype=np.float32) / 255.0
    height = np.asarray(img.filter(ImageFilter.GaussianBlur(12)), dtype=np.float32) / 255.0
    gy, gx = np.gradient(height)
    # Light from the upper left, slightly toward the viewer.
    lx, ly, lz = -0.55, -0.65, 0.52
    mag = np.sqrt(gx * gx * 220 + gy * gy * 220 + 1.0)
    nx, ny, nz = -gx * 14.8 / mag, -gy * 14.8 / mag, 1.0 / mag
    diffuse = np.clip(nx * lx + ny * ly + nz * lz, 0.0, 1.0)
    value = 0.28 + 0.72 * diffuse
    value *= 0.55 + 0.6 * np.clip(height * 1.35, 0, 1)      # core brighter than rim
    return np.clip(value, 0, 1) * (mask > 0.5)


def to_ascii(img, cols, rows):
    a = shade(img)
    cover = np.asarray(img, dtype=np.float32) / 255.0
    h, w = a.shape
    out = []
    n = len(RAMP2) - 1
    for r in range(rows):
        y0, y1 = int(r * h / rows), int((r + 1) * h / rows)
        line = ""
        for c in range(cols):
            x0, x1 = int(c * w / cols), int((c + 1) * w / cols)
            cov = cover[y0:y1, x0:x1].mean()
            if cov < 0.12:
                line += " "
                continue
            v = a[y0:y1, x0:x1].sum() / max(1.0, (cover[y0:y1, x0:x1] > 0.5).sum())
            idx = int(np.clip(round(v * n * 1.15), 2, n))
            line += RAMP2[idx]
        out.append(line.rstrip())
    return out


def to_dots(img, cols, rows):
    """Halftone grid: one byte per square cell, 0 = empty, 1..255 = tone.
    The tone folds the embossed shading into coverage so dots are large in
    the lit core of the body and shrink toward the silhouette edge."""
    a = shade(img)
    cover = np.asarray(img, dtype=np.float32) / 255.0
    h, w = a.shape
    out = bytearray()
    for r in range(rows):
        y0, y1 = int(r * h / rows), int((r + 1) * h / rows)
        for c in range(cols):
            x0, x1 = int(c * w / cols), int((c + 1) * w / cols)
            cov = float(cover[y0:y1, x0:x1].mean())
            if cov < 0.18:
                out.append(0)
                continue
            lit = a[y0:y1, x0:x1].sum() / max(1.0, (cover[y0:y1, x0:x1] > 0.5).sum())
            lit = np.clip((lit - 0.45) / 0.45, 0.0, 1.0) ** 1.3
            tone = np.clip((0.12 + 0.88 * lit) * min(1.0, cov * 1.15), 0.0, 1.0)
            out.append(max(1, int(round(tone * 255))))
    return bytes(out)


def bake_dots(out, cols, count):
    """EDOT: "EDOT" u32 cols rows frames, then frames * rows * cols bytes."""
    import struct
    imgs = [wolf(2 * math.pi * i / count) for i in range(count)]
    box = crop_bbox(imgs)
    pad = 10
    box = (max(0, box[0] - pad), max(0, box[1] - pad), min(W, box[2] + pad), min(H, box[3] + pad))
    imgs = [im.crop(box) for im in imgs]
    bw, bh = box[2] - box[0], box[3] - box[1]
    rows = max(4, round(cols * bh / bw))        # square cells
    with open(out, "wb") as handle:
        handle.write(b"EDOT" + struct.pack("<III", cols, rows, count))
        for im in imgs:
            handle.write(to_dots(im, cols, rows))


def crop_bbox(frames_img):
    """Common crop box over all frames."""
    box = None
    for im in frames_img:
        b = im.getbbox()
        if b:
            box = b if box is None else (min(box[0], b[0]), min(box[1], b[1]), max(box[2], b[2]), max(box[3], b[3]))
    return box


def main():
    if sys.argv[1] == "--dots":
        bake_dots(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
        return
    out, cols, rows, count = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
    preview = None
    if "--preview" in sys.argv:
        preview = sys.argv[sys.argv.index("--preview") + 1]
    imgs = [wolf(2 * math.pi * i / count) for i in range(count)]
    box = crop_bbox(imgs)
    pad = 12
    box = (max(0, box[0] - pad), max(0, box[1] - pad), min(W, box[2] + pad), min(H, box[3] + pad))
    imgs = [im.crop(box) for im in imgs]
    bw, bh = box[2] - box[0], box[3] - box[1]
    rows = max(4, round(cols * bh / bw / 2.0))   # a text cell is ~1:2
    frames = [to_ascii(im, cols, rows) for im in imgs]
    with open(out, "w") as handle:
        handle.write(f"{cols} {rows} {count}\n")
        for frame in frames:
            for line in frame:
                handle.write(line.ljust(cols) + "\n")
    if preview:
        font = ImageFont.truetype("/usr/share/fonts/TTF/JetBrainsMonoNLNerdFontMono-Regular.ttf", 14)
        cw, ch = 9, 18
        sheet = Image.new("RGB", (cols * cw * 2 + 20, (rows * ch + 10) * ((count + 1) // 2)), (10, 11, 13))
        dr = ImageDraw.Draw(sheet)
        for i, frame in enumerate(frames):
            ox, oy = (i % 2) * (cols * cw + 20), (i // 2) * (rows * ch + 10)
            for r, line in enumerate(frame):
                dr.text((ox, oy + r * ch), line, font=font, fill=(233, 228, 216))
        sheet.save(preview)


if __name__ == "__main__":
    main()
