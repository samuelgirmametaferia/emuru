#!/usr/bin/env python3
"""Bakes the shared wallpaper collection (original procedural art).

Every rice can show any of these; Settings and the desktop menus list
/system/assets/wall-*.img, QOI-encoded (tools/qoi.py; read by ui_image_read).

    aurora    night sky, green-violet curtains, sparse stars
    dune      layered desert ridges under a low sun
    tide      soft gradient mesh in blue and teal
    graphite  near-black with a diagonal light and fine grain
    bloom     translucent ribbons over deep blue (Windows rice default)
    paper     warm light paper with a faint dot grid (light rices)

Usage: bake_wallpapers.py OUT_DIR
"""
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qoi  # noqa: E402

W, H = 1600, 900


def save(path, rgb):
    rgb = np.clip(rgb, 0, 255)
    h, w, _ = rgb.shape
    # Ordered dither removes gradient banding at 8 bits.
    bayer = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], np.float32) / 16.0 - 0.5
    rgb = rgb + np.tile(bayer, (h // 4 + 1, w // 4 + 1))[:h, :w, None]
    bgra = np.concatenate([rgb[:, :, [2, 1, 0]], np.full((h, w, 1), 255, np.float32)], axis=2)
    with open(path, "wb") as f:
        f.write(qoi.encode_bgra(np.clip(bgra + 0.5, 0, 255).astype(np.uint8).tobytes(), w, h))


def grid():
    y, x = np.mgrid[0:H, 0:W].astype(np.float32)
    return x / W, y / H


def mix(a, b, t):
    a, b = np.asarray(a, np.float32), np.asarray(b, np.float32)
    return a * (1 - t[..., None]) + b * t[..., None]


def blob(u, v, cx, cy, sx, sy):
    return np.exp(-(((u - cx) / sx) ** 2 + ((v - cy) / sy) ** 2))


def aurora():
    u, v = grid()
    rgb = mix([5, 9, 22], [12, 24, 44], np.clip(v * 1.1, 0, 1))
    rng = np.random.default_rng(7)
    stars = rng.random((H, W)) > 0.9992
    rgb[stars] += (150 * (1 - v[stars]))[..., None]
    for k, (base, amp, freq, phase, low, high, height) in enumerate((
            (0.62, 0.06, 1.3, 0.4, [60, 230, 150], [90, 80, 220], 0.42),
            (0.55, 0.05, 2.1, 2.2, [70, 210, 190], [150, 90, 230], 0.30),
            (0.68, 0.04, 2.9, 4.0, [80, 240, 140], [60, 120, 230], 0.22))):
        edge = base + amp * np.sin(u * freq * np.pi + phase) + 0.012 * np.sin(u * 23 + k * 2)
        d = (edge - v) / height                     # 0 at the lower edge, 1 at the top of the curtain
        body = np.where(d >= 0, np.exp(-np.maximum(d, 0) * 2.6), np.exp(np.minimum(d, 0) * 28.0))
        body *= np.clip(1 - d, 0, 1) ** 0.6
        rays = 0.55 + 0.45 * (0.5 + 0.5 * np.sin(u * 160 + 3 * np.sin(u * 9 + k))) ** 3
        reach = 0.5 + 0.5 * np.sin(u * 2.3 * np.pi + phase * 1.7)   # curtains fade along their length
        col = mix(low, high, np.clip(d * 1.4, 0, 1))
        rgb += col * (body * rays * reach * 0.62)[..., None]
    land = 0.86 + 0.02 * np.sin(u * 7.0) + 0.012 * np.sin(u * 19.0 + 1.0)
    rgb[v > land] = mix([6, 8, 14], [3, 4, 8], np.clip((v - land) * 6, 0, 1))[v > land]
    return rgb


def dune():
    u, v = grid()
    sky = mix([238, 170, 120], [92, 70, 120], np.clip(1 - v * 1.6, 0, 1))
    sun = blob(u, v, 0.68, 0.36, 0.09, 0.09)
    rgb = sky + np.asarray([255, 225, 170], np.float32) * (sun ** 1.5 * 0.9)[..., None]
    layers = ((0.52, [176, 104, 82], 0.035, 2.2), (0.60, [150, 82, 70], 0.045, 3.1),
              (0.70, [116, 62, 60], 0.05, 1.7), (0.82, [70, 38, 44], 0.06, 2.6))
    for i, (base, col, amp, freq) in enumerate(layers):
        ridge = base + amp * np.sin(u * freq * np.pi + i * 1.3) + amp * 0.4 * np.sin(u * freq * 3.7 + i)
        mask = v > ridge
        shade = np.clip((v - ridge) * 6, 0, 1)
        lit = np.asarray(col, np.float32) * (1.12 - 0.25 * shade)[..., None]
        rgb[mask] = lit[mask]
    return rgb


def tide():
    u, v = grid()
    rgb = mix([10, 32, 58], [8, 18, 34], v)
    for cx, cy, sx, sy, col in ((0.22, 0.30, 0.35, 0.30, [40, 140, 190]), (0.78, 0.70, 0.40, 0.35, [20, 170, 160]),
                                (0.60, 0.20, 0.25, 0.22, [90, 110, 220]), (0.30, 0.85, 0.30, 0.25, [16, 90, 120])):
        rgb += np.asarray(col, np.float32) * (blob(u, v, cx, cy, sx, sy) * 0.75)[..., None]
    wave = 0.5 + 0.5 * np.sin((u * 3.0 + v * 1.4) * np.pi + np.sin(v * 5.0) * 0.8)
    rgb *= (0.92 + 0.08 * wave)[..., None]
    return rgb


def graphite():
    u, v = grid()
    rgb = mix([20, 22, 26], [10, 11, 13], np.clip(v * 0.7 + u * 0.3, 0, 1))
    light = np.clip(1 - np.abs((u - v * 0.55) - 0.32) / 0.22, 0, 1) ** 2
    rgb += np.asarray([30, 30, 34], np.float32) * light[..., None]
    rng = np.random.default_rng(3)
    rgb += (rng.random((H, W)) - 0.5)[..., None] * 5
    return rgb


def bloom():
    u, v = grid()
    rgb = mix([8, 30, 92], [2, 10, 40], np.clip(v * 0.8 + (1 - u) * 0.2, 0, 1))
    cx, cy = 0.5, 0.58
    ang = np.arctan2(v - cy, (u - cx) * 1.6)
    rad = np.hypot((u - cx) * 1.6, v - cy)
    for i in range(7):
        a0 = -np.pi / 2 + (i - 3) * 0.38
        width = 0.16
        da = np.angle(np.exp(1j * (ang - a0)))
        petal = np.exp(-(da / width) ** 2) * np.exp(-((rad - 0.28) / 0.17) ** 2)
        col = np.asarray([[70, 150, 255], [120, 120, 255], [80, 200, 255]][i % 3], np.float32)
        rgb = rgb * (1 - 0.45 * petal[..., None]) + col * (0.62 * petal)[..., None]
    glow = blob(u, v, cx, cy - 0.06, 0.25, 0.18)
    rgb += np.asarray([60, 110, 220], np.float32) * (glow * 0.35)[..., None]
    return rgb


def paper():
    u, v = grid()
    rgb = mix([246, 243, 236], [232, 227, 216], np.clip(v * 0.6 + u * 0.4, 0, 1))
    y, x = np.mgrid[0:H, 0:W]
    dots = ((x % 28) < 2) & ((y % 28) < 2)
    rgb[dots] -= 16
    return rgb


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, fn in (("aurora", aurora), ("dune", dune), ("tide", tide), ("graphite", graphite),
                     ("bloom", bloom), ("paper", paper)):
        image = fn()
        save(os.path.join(out, f"wall-{name}.img"), image)
        # 240x135 thumbnail for Settings (box filter, 1600/240 is not integral)
        h, w, _ = image.shape
        ys = (np.arange(135) * h / 135).astype(int)
        xs = (np.arange(240) * w / 240).astype(int)
        thumb = np.clip(image, 0, 255)[ys][:, xs]
        save(os.path.join(out, f"thumb-{name}.img"), thumb)
    print("wallpapers baked")


if __name__ == "__main__":
    main()
