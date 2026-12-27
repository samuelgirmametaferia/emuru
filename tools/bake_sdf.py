#!/usr/bin/env python3
"""Bakes TrueType fonts into Emuru ESDF signed-distance-field atlases.

One small atlas per family renders crisply at any size on the GPU: the glyph
quad is sampled with a linear filter and thresholded in a fragment shader, so
there is no per-size bitmap set (the old format needed 60 files, 10 MB).

ESDF v2, little endian:
  header : "ESDF" u32 version(2) u32 base_px u32 spread f32 ascent f32 descent
           f32 line_gap u32 atlas_w u32 atlas_h u32 glyph_count u32 kern_count
  glyph  : u32 codepoint u16 x y w h  f32 left top advance
           (x,y,w,h = atlas rect incl. SDF padding; left/top are the rect's
            offset from the pen origin, in base_px units, y down from baseline
            => top = distance from baseline up to rect top)
  kern   : u32 left u32 right f32 adjust   (base_px units)
  pixels : atlas_w * atlas_h bytes, 128 = outline, >128 inside

Usage: bake_sdf.py OUT_DIR
"""
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

import fontdir

BASE_PX = 48
SPREAD = 7          # SDF radius in base pixels
OVERSAMPLE = 3      # hi-res factor used to compute the exact distance field
INF = 1e9

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FONTS = os.path.join(ROOT, "assets", "fonts")
ICONS = "MaterialSymbolsOutlined[FILL,GRAD,opsz,wght].ttf"
OPEN_SANS = "OpenSans[wdth,wght].ttf"      # the one variable file of google/fonts

TEXT_SET = (
    list(range(0x20, 0x7F)) + list(range(0xA0, 0x100))
    + [0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x20AC, 0x2122,
       0x2190, 0x2191, 0x2192, 0x2193, 0x2713, 0x2715, 0x00B7, 0x2318, 0x25CF, 0x25CB]
)
MONO_SET = TEXT_SET + list(range(0x2500, 0x25A0)) + [0x2588, 0x2591, 0x2592, 0x2593]

# name -> (path, codepoints, variation axes or None)
FAMILIES = {
    "instrument-sans": (f"{FONTS}/InstrumentSans-Regular.ttf", TEXT_SET, None),
    "instrument-sans-bold": (f"{FONTS}/InstrumentSans-Bold.ttf", TEXT_SET, None),
    "instrument-serif": (f"{FONTS}/InstrumentSerif-Regular.ttf", TEXT_SET, None),
    "instrument-serif-italic": (f"{FONTS}/InstrumentSerif-Italic.ttf", TEXT_SET, None),
    "geist-mono": (f"{FONTS}/GeistMono-Regular.ttf", MONO_SET, None),
    "geist-mono-bold": (f"{FONTS}/GeistMono-Bold.ttf", TEXT_SET, None),
}

# Fonts from outside the repository: name -> (file names, codepoints, axes).
# A distribution's static file comes first, then the upstream one.
EXTERNAL = {
    "open-sans": (["OpenSans-Regular.ttf", OPEN_SANS], TEXT_SET, {"wght": 400}),
    "open-sans-semibold": (["OpenSans-SemiBold.ttf", OPEN_SANS], TEXT_SET, {"wght": 600}),
    "open-sans-light": (["OpenSans-Light.ttf", OPEN_SANS], TEXT_SET, {"wght": 300}),
    "jetbrains-mono": (["JetBrainsMonoNLNerdFontMono-Regular.ttf", "JetBrainsMono-Regular.ttf"], MONO_SET, None),
    "jetbrains-mono-bold": (["JetBrainsMonoNLNerdFontMono-Bold.ttf", "JetBrainsMono-Bold.ttf"], TEXT_SET, None),
    "icons": ([ICONS], None, [0, 0, 24, 350]),       # FILL GRAD opsz wght
    "icons-fill": ([ICONS], None, [1, 0, 24, 400]),
}

ICON_NAMES = [
    "folder", "folder_open", "description", "terminal", "edit_note", "calculate", "deployed_code",
    "view_in_ar", "play_circle", "movie", "settings", "monitoring", "school", "search", "wifi",
    "volume_up", "battery_full", "minimize", "crop_square", "close", "filter_none", "grid_view",
    "power_settings_new", "person", "home", "arrow_back", "arrow_forward", "arrow_upward",
    "chevron_right", "keyboard_arrow_up", "notifications", "chat", "image", "music_note",
    "desktop_windows", "apps", "info", "memory", "speed", "save", "add", "refresh", "delete",
    "content_copy", "lock", "language", "storage", "developer_board", "sports_esports",
    "palette", "brush", "photo_library", "videocam", "pause", "play_arrow", "skip_next",
    "skip_previous", "check", "expand_more", "chat_bubble", "web", "dashboard", "hub", "lan",
    "microchip", "thermostat", "lightbulb", "bolt", "timeline", "monitor_heart", "terminal",
    "cpu", "pest_control", "schedule", "timer", "calendar_month", "sensors", "schema", "account_tree", "stacks", "database",
]


def edt_squared(zero_mask):
    """Exact squared Euclidean distance to the nearest True pixel of
    `zero_mask` (separable brute-force transform, vectorised)."""
    f = np.where(zero_mask, 0.0, INF).astype(np.float32)
    for axis in (0, 1):
        g = np.moveaxis(f, axis, -1)                   # (..., n)
        n = g.shape[-1]
        idx = np.arange(n, dtype=np.float32)
        cost = (idx[:, None] - idx[None, :]) ** 2      # (n, n) [i, j]
        out = np.empty_like(g)
        for row in range(g.shape[0]):
            out[row] = np.min(g[row][None, :] + cost, axis=1)
        f = np.moveaxis(out, -1, axis)
    return f


def signed_distance(inside):
    """Positive inside, negative outside, in pixels."""
    to_outside = np.sqrt(edt_squared(~inside))   # distance of inside px to background
    to_inside = np.sqrt(edt_squared(inside))
    return np.where(inside, to_outside - 0.5, -(to_inside - 0.5))


def render_glyph(font, ch, size_hi):
    """Returns (inside_mask_hi, left_hi, top_hi) for one glyph at hi-res."""
    ascent, descent = font.getmetrics()
    pad = SPREAD * OVERSAMPLE + 2
    bbox = font.getbbox(ch, anchor="ls")
    x0, y0, x1, y1 = bbox
    w, h = max(1, x1 - x0) + 2 * pad, max(1, y1 - y0) + 2 * pad
    image = Image.new("L", (w, h), 0)
    ImageDraw.Draw(image).text((pad - x0, pad - y0), ch, font=font, fill=255, anchor="ls")
    return np.asarray(image) >= 128, x0 - pad, y0 - pad


def tile_of(inside):
    """The distance field of a hi-res mask, sampled at atlas resolution."""
    value = np.clip(0.5 + signed_distance(inside) / (2 * SPREAD * OVERSAMPLE), 0.0, 1.0)
    h_hi, w_hi = value.shape
    w, h = w_hi // OVERSAMPLE, h_hi // OVERSAMPLE
    ys = (np.arange(h) * OVERSAMPLE + OVERSAMPLE // 2)
    xs = (np.arange(w) * OVERSAMPLE + OVERSAMPLE // 2)
    return (value[np.ix_(ys, xs)] * 255.0 + 0.5).astype(np.uint8), w, h


def drawn_icons(name, out_dir):
    """The icon families without the Material Symbols font (draw_icons.py)."""
    sys.path.insert(0, HERE)
    import draw_icons
    glyphs = []
    pad = SPREAD
    for cp in sorted(draw_icons.ICONS):
        hi = Image.new("L", ((BASE_PX + 2 * pad) * OVERSAMPLE,) * 2, 0)
        hi.paste(draw_icons.mask(cp, BASE_PX * OVERSAMPLE), (pad * OVERSAMPLE, pad * OVERSAMPLE))
        tile, w, h = tile_of(np.asarray(hi) >= 128)
        glyphs.append([cp, tile, w, h, -float(pad), float(BASE_PX - 4 + pad), float(BASE_PX)])
    return write_atlas(name, glyphs, [], BASE_PX - 4, 4, out_dir)


def bake(name, path, codepoints, axes, out_dir):
    hi = BASE_PX * OVERSAMPLE
    font = ImageFont.truetype(path, hi)
    if isinstance(axes, dict):
        # A variable text font: set the named axes and keep the others' defaults.
        # A static file has none to set.
        from fontTools.ttLib import TTFont
        table = TTFont(path)
        axes = [axes.get(a.axisTag, a.defaultValue) for a in table["fvar"].axes] if "fvar" in table else None
    if axes:
        font.set_variation_by_axes(axes)
    if codepoints is None:
        from fontTools.ttLib import TTFont
        cmap = TTFont(path).getBestCmap()
        first = {}
        for cp, glyph in cmap.items():
            first.setdefault(glyph, cp)
        codepoints = sorted({first[n] for n in ICON_NAMES if n in first})
    ascent, descent = font.getmetrics()
    glyphs = []
    for cp in sorted(set(codepoints)):
        ch = chr(cp)
        try:
            advance = font.getlength(ch) / OVERSAMPLE
            inside, left_hi, top_hi = render_glyph(font, ch, hi)
        except Exception:
            continue
        if not inside.any():
            glyphs.append([cp, None, 0, 0, 0.0, 0.0, advance])
            continue
        tile, w, h = tile_of(inside)
        # left/top measured from pen origin / baseline in base px.
        glyphs.append([cp, tile, w, h, left_hi / OVERSAMPLE, -top_hi / OVERSAMPLE, advance])
    # Kerning for common pairs (letters, digits, a little punctuation).
    kerns = []
    mono = name.endswith("mono") or "mono" in name
    if not mono and name != "icons" and name != "icons-fill":
        base = ImageFont.truetype(path, BASE_PX)
        if axes:
            base.set_variation_by_axes(axes)
        pool = [chr(c) for c in list(range(0x21, 0x7F))]
        lengths = {c: base.getlength(c) for c in pool}
        for a in pool:
            for b in pool:
                adj = base.getlength(a + b) - lengths[a] - lengths[b]
                if abs(adj) >= 0.35:
                    kerns.append((ord(a), ord(b), adj))
    base_font = ImageFont.truetype(path, BASE_PX)
    if axes:
        base_font.set_variation_by_axes(axes)
    asc, desc = base_font.getmetrics()
    return write_atlas(name, glyphs, kerns, asc, desc, out_dir)


def write_atlas(name, glyphs, kerns, asc, desc, out_dir):
    atlas_w = 1024
    x = y = row_h = 0
    for g in glyphs:
        w, h = g[2], g[3]
        if x + w + 1 > atlas_w:
            x, y, row_h = 0, y + row_h + 1, 0
        g.append((x, y))
        x += w + 1
        row_h = max(row_h, h)
    atlas_h = y + row_h + 1
    atlas = np.zeros((atlas_h, atlas_w), np.uint8)
    for g in glyphs:
        if g[1] is not None:
            gx, gy = g[7]
            atlas[gy:gy + g[3], gx:gx + g[2]] = g[1]
    data = bytearray()
    data += struct.pack("<4sIIIfffIIII", b"ESDF", 2, BASE_PX, SPREAD, float(asc), float(desc), 0.0,
                        atlas_w, atlas_h, len(glyphs), len(kerns))
    for cp, _tile, w, h, left, top, adv, (gx, gy) in glyphs:
        data += struct.pack("<IHHHHfff", cp, gx, gy, w, h, left, top, adv)
    for a, b, adj in kerns:
        data += struct.pack("<IIf", a, b, adj)
    data += atlas.tobytes()
    with open(os.path.join(out_dir, f"{name}.sdf"), "wb") as handle:
        handle.write(data)
    return len(data)


def main():
    out = sys.argv[1]
    only = set(sys.argv[2:])
    os.makedirs(out, exist_ok=True)
    total = 0
    families = dict(FAMILIES)
    for name, (files, cps, axes) in EXTERNAL.items():
        path = fontdir.find(*files)
        if path:
            families[name] = (path, cps, axes)
        elif not only or name in only:
            if name.startswith("icons"):
                total += drawn_icons(name, out)
                print(f"{name}: {files[-1]} not found, using drawn icons")
                continue
            print(f"skip {name}: {files[-1]} not found (set EMURU_FONT_DIR)")
    for name, (path, cps, axes) in families.items():
        if only and name not in only:
            continue
        size = bake(name, path, cps, axes, out)
        total += size
        print(f"{name}.sdf {size / 1024:.0f} KiB")
    print(f"total {total / 1024:.0f} KiB")


if __name__ == "__main__":
    main()
