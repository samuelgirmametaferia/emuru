#!/usr/bin/env python3
"""Bakes the Windows rice wallpaper (abstract light beams, original art).

Usage: bake.py OUT_DIR   -> OUT_DIR/wallpaper.img  ("EIMG" w h BGRA8)
"""
import math
import os
import struct
import sys

import numpy as np


def save_image(path, rgba):
    height, width, _ = rgba.shape
    bgra = rgba[:, :, [2, 1, 0, 3]].astype(np.uint8)
    with open(path, "wb") as handle:
        handle.write(b"EIMG" + struct.pack("<II", width, height))
        handle.write(bgra.tobytes())


def wallpaper(width=960, height=540):
    """Deep blue field with soft volumetric light beams fanning from a glow:
    the mood of the Windows 10 hero image, original composition."""
    y, x = np.mgrid[0:height, 0:width].astype(np.float32)
    u, v = x / width, y / height
    base = np.zeros((height, width, 3), np.float32)
    # Vertical/horizontal gradient: near-black navy to saturated blue.
    base[..., 0] = 2 + 10 * u
    base[..., 1] = 12 + 40 * u * (1 - v * 0.4)
    base[..., 2] = 38 + 110 * u ** 1.2
    # Light source slightly right of centre.
    cx, cy = 0.66 * width, 0.46 * height
    dx, dy = x - cx, y - cy
    dist = np.sqrt(dx * dx + dy * dy) / width
    angle = np.arctan2(dy, dx)
    glow = np.exp(-dist * 7.0)
    beams = np.zeros_like(dist)
    for centre, spread, power in ((math.pi, 0.22, 1.0), (2.75, 0.10, 0.7), (-2.80, 0.12, 0.6),
                                  (2.35, 0.06, 0.45), (-2.30, 0.07, 0.4), (0.25, 0.30, 0.25)):
        delta = np.angle(np.exp(1j * (angle - centre)))
        beams += power * np.exp(-(delta / spread) ** 2) * np.exp(-dist * 1.6)
    light = np.clip(glow * 1.2 + beams * 0.85, 0, 2.2)
    base[..., 0] += light * 40
    base[..., 1] += light * 120
    base[..., 2] += light * 225
    # Bright core.
    core = np.exp(-dist * 30.0)
    base += core[..., None] * np.array([120, 200, 255], np.float32)
    # Floor reflection: subtle lighter band near the bottom.
    base[..., 2] += 30 * np.exp(-((v - 0.95) / 0.12) ** 2) * u
    # Vignette and film grain to avoid banding.
    vignette = 1 - 0.45 * ((u - 0.55) ** 2 + (v - 0.5) ** 2)
    base *= vignette[..., None]
    rng = np.random.default_rng(7)
    base += rng.normal(0, 1.2, base.shape)
    rgb = np.clip(base, 0, 255)
    rgba = np.concatenate([rgb, np.full((height, width, 1), 255, np.float32)], axis=2)
    return rgba



def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    save_image(os.path.join(out, "wallpaper.img"), wallpaper())
    print("windows rice: wallpaper baked")


if __name__ == "__main__":
    main()
