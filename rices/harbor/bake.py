#!/usr/bin/env python3
"""Bakes the Harbor wallpaper: a calm topographic survey map (original art).

Cool blue-grey paper, soft light from the upper left, and contour lines of a
smooth procedural terrain: every fifth line is an index contour, drawn a
little darker, the way survey sheets mark elevation.

Usage: bake.py OUT_DIR   -> OUT_DIR/wallpaper.img  (QOI, tools/qoi.py)
"""
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import qoi  # noqa: E402


def save_image(path, rgb):
    height, width, _ = rgb.shape
    bgra = np.concatenate([rgb[:, :, [2, 1, 0]], np.full((height, width, 1), 255, np.float32)], axis=2)
    with open(path, "wb") as handle:
        handle.write(qoi.encode_bgra(np.clip(bgra, 0, 255).astype(np.uint8).tobytes(), width, height))


def terrain(u, v):
    """Smooth height field: a few broad hills and a ridge, no noise texture."""
    h = np.zeros_like(u)
    for cx, cy, sx, sy, a in ((0.30, 0.40, 0.22, 0.18, 1.0), (0.72, 0.62, 0.18, 0.24, 0.85),
                              (0.58, 0.18, 0.14, 0.10, 0.55), (0.12, 0.85, 0.20, 0.14, 0.45),
                              (0.92, 0.22, 0.12, 0.16, 0.40)):
        h += a * np.exp(-(((u - cx) / sx) ** 2 + ((v - cy) / sy) ** 2))
    h += 0.18 * np.sin(u * 5.1 + v * 2.3) * np.cos(v * 4.2 - u * 1.7)
    h += 0.10 * np.sin(u * 9.0 - v * 7.5 + 1.3)
    return h


def wallpaper(width=1600, height=900):
    y, x = np.mgrid[0:height, 0:width].astype(np.float32)
    u, v = x / width, y / height * (height / width)
    # Paper: cool blue-grey, lighter toward the upper left.
    top = np.array([226, 233, 239], np.float32)
    bottom = np.array([196, 210, 222], np.float32)
    t = np.clip(0.55 * (y / height) + 0.45 * (x / width), 0, 1)[..., None]
    rgb = top * (1 - t) + bottom * t
    light = np.exp(-(((x / width) - 0.22) ** 2 / 0.10 + ((y / height) - 0.15) ** 2 / 0.12))
    rgb += light[..., None] * np.array([14, 12, 9], np.float32)
    # Contours with constant on-screen width: distance to the nearest level
    # divided by the gradient magnitude.
    levels = 26.0
    f = terrain(u, v) * levels
    gy, gx = np.gradient(f)
    grad = np.sqrt(gx * gx + gy * gy) + 1e-4
    dist = np.abs(f - np.round(f)) / grad                 # in pixels
    line = np.clip(1.0 - (dist - 0.35) / 0.9, 0, 1)        # ~1.2px antialiased
    index = (np.round(f).astype(np.int32) % 5) == 0
    ink = np.where(index[..., None], np.array([126, 148, 170], np.float32), np.array([250, 252, 253], np.float32))
    alpha = np.where(index, 0.42, 0.55) * line
    rgb = rgb * (1 - alpha[..., None]) + ink * alpha[..., None]
    # Gentle vignette and grain against banding.
    vig = 1 - 0.10 * (((x / width) - 0.5) ** 2 + ((y / height) - 0.45) ** 2) * 2.2
    rgb *= vig[..., None]
    rgb += np.random.default_rng(11).normal(0, 0.9, rgb.shape)
    return rgb


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    save_image(os.path.join(out, "wallpaper.img"), wallpaper())
    print("harbor rice: wallpaper baked")


if __name__ == "__main__":
    main()
