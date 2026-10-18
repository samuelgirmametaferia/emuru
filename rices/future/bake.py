#!/usr/bin/env python3
"""Bakes the Future scene (original art): an aurora over a mountain lake.

  wallpaper.img  the whole scene, for software rendering (no live sky)
  range.img      mountains and lake only, alpha 0 in the sky, laid over the
                 GPU's live aurora ("live:aurora", user/ui/aurora.c)

Night sky, three curtains of light (sharp lower edge, rays fading upward,
green turning violet with height), two mountain ranges with moonlit snow on
their upper slopes, and a still lake that mirrors the sky with a slight
ripple. Usage: bake.py OUT_DIR
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import qoi  # noqa: E402

W, H = 1920, 1080
HORIZON = int(H * 0.64)
rng = np.random.default_rng(1636)


def save(path, rgb, alpha=None):
    a = np.full((H, W, 1), 255.0) if alpha is None else alpha[:, :, None] * 255.0
    bgra = np.concatenate([rgb[:, :, [2, 1, 0]], a], axis=2)
    with open(path, "wb") as handle:
        handle.write(qoi.encode_bgra(np.clip(bgra, 0, 255).astype(np.uint8).tobytes(), W, H))


def ridge(x, seed, octaves, base, amp):
    """Mountain profile: sum of sharpened sines (abs folds make peaks)."""
    r = np.random.default_rng(seed)
    h = np.zeros_like(x)
    a, f = amp, 1.0
    for _ in range(octaves):
        phase = r.uniform(0, 2 * np.pi)
        h += a * (1 - np.abs(np.sin(x * f * np.pi * 2.2 + phase)))
        a *= 0.48
        f *= 2.07
    return base - h


def sky():
    y = np.linspace(0, 1, HORIZON)[:, None]
    top, horizon = np.array([3, 6, 14.0]), np.array([14, 30, 44.0])
    g = top + (horizon - top) * (y ** 1.7)[:, :, None]
    img = np.broadcast_to(g, (HORIZON, W, 3)).copy()
    # Aurora curtains: L = phase, base height (fraction of the sky), strength.
    x = np.linspace(0, 1, W)[None, :]
    yy = np.arange(HORIZON)[:, None].astype(np.float64)
    green, teal, violet = np.array([80, 240, 168.0]), np.array([60, 200, 210.0]), np.array([150, 110, 255.0])
    # Each curtain lives in part of the sky only (a horizontal envelope), so
    # the light reads as drifting veils rather than stacked bands.
    for phase, base, strength, centre, width in ((0.3, 0.60, 1.0, 0.60, 0.20), (2.1, 0.44, 0.6, 0.22, 0.13),
                                                 (4.0, 0.26, 0.45, 0.85, 0.10)):
        edge = HORIZON * (base + 0.10 * np.sin(x * 5.0 + phase) + 0.05 * np.sin(x * 13.0 + phase * 2.3))
        rays = 0.7 + 0.3 * np.abs(np.sin(x * 140 + phase) * np.sin(x * 57 + phase * 1.7))
        above = edge - yy                       # > 0 above the lower edge
        lower = np.exp(-np.maximum(-above, 0) / 10.0)          # sharp fall below
        upper = np.exp(-np.maximum(above, 0) / (HORIZON * 0.13))  # fade upward
        envelope = np.exp(-((x - centre) / width) ** 4)
        band = np.where(above >= 0, upper, lower) * rays * strength * envelope
        height = np.clip(above / (HORIZON * 0.35), 0, 1)[:, :, None]
        colour = np.where(height < 0.5, green + (teal - green) * height * 2, teal + (violet - teal) * (height - 0.5) * 2)
        img += band[:, :, None] * colour * 0.7
    # Stars: fewer and fainter towards the horizon and inside the light.
    count = 2600
    sx = rng.integers(0, W, count)
    sy = (rng.random(count) ** 1.6 * HORIZON * 0.92).astype(int)
    bright = rng.random(count) ** 3 * 200 + 30
    for px, py, b in zip(sx, sy, bright):
        fall = 1 - py / HORIZON
        img[py, px] += b * fall
        if b > 170:
            for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                if 0 <= px + dx < W and 0 <= py + dy < HORIZON:
                    img[py + dy, px + dx] += b * 0.35 * fall
    return img


def ranges(img):
    """Draws both ranges into the sky image; returns the land mask."""
    x = np.linspace(0, 1, W)
    far = ridge(x, 7, 4, HORIZON - 4, H * 0.16)
    near = ridge(x * 0.8 + 0.13, 11, 4, HORIZON + 2, H * 0.08)
    far = np.minimum(far, HORIZON)
    yy = np.arange(HORIZON)[:, None]
    mask = np.zeros((HORIZON, W))
    for top, body, snow_line, lit in ((far, np.array([26, 34, 50.0]), H * 0.08, np.array([150, 166, 188.0])),
                                      (near, np.array([9, 13, 20.0]), H * 0.05, np.array([60, 72, 92.0]))):
        inside = yy >= top[None, :]
        slope = np.convolve(np.gradient(top), np.ones(15) / 15, mode='same')[None, :]
        depth = (yy - top[None, :]) / (HORIZON - top[None, :] + 1)
        # Snow on the upper slopes, brighter on faces turned to the moon (left).
        height = HORIZON - top[None, :]
        snow = np.clip((height - snow_line) / (H * 0.05), 0, 1) * np.clip(1 - depth * 3.2, 0, 1)
        face = np.clip(0.55 + slope * 0.9, 0.15, 1.0)
        colour = body + (lit - body) * (snow * face)[:, :, None]
        colour = colour * (1 - 0.35 * depth[:, :, None])
        img[inside] = colour[inside]
        mask[inside] = 1
    # A thin mist where the land meets the water.
    mist = np.exp(-((HORIZON - yy) / 10.0) ** 2) * 0.35
    img += mist[:, :, None] * np.array([40, 70, 80.0])
    return mask


def lake(upper):
    rows = H - HORIZON
    src = np.clip(HORIZON - 1 - np.arange(rows), 0, HORIZON - 1)
    reflect = upper[src].copy()
    # Ripple: a gentle horizontal wobble that grows towards the viewer.
    out = np.empty_like(reflect)
    xs = np.arange(W)
    for r in range(rows):
        shift = np.sin(r * 0.9 + xs * 0.004) * (0.5 + r * 0.012) + np.sin(r * 0.31)
        out[r] = reflect[r, np.clip((xs + shift).astype(int), 0, W - 1)]
    fade = (0.42 - 0.22 * np.linspace(0, 1, rows))[:, None, None]
    water = np.array([4, 8, 14.0])
    out = out * fade + water * (1 - fade)
    # Thin specular lines on the surface.
    lines = (rng.random((rows, 1)) > 0.93) * np.linspace(0.05, 0.2, rows)[:, None]
    out += lines[:, :, None] * np.array([90, 160, 150.0])
    return out


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    upper = sky()
    land = ranges(upper)
    water = lake(upper)
    scene = np.concatenate([upper, water], axis=0)
    save(os.path.join(out, "wallpaper.img"), scene)
    alpha = np.concatenate([land, np.ones((H - HORIZON, W))], axis=0)
    # Feather the ridge edge one pixel so it never stair-steps over the live sky.
    soft = alpha.copy()
    soft[1:-1, 1:-1] = (alpha[1:-1, 1:-1] * 4 + alpha[:-2, 1:-1] + alpha[2:, 1:-1] + alpha[1:-1, :-2] + alpha[1:-1, 2:]) / 8
    save(os.path.join(out, "range.img"), scene, soft)
    print(f"future: wallpaper.img and range.img ({W}x{H}) -> {out}")


if __name__ == "__main__":
    main()
