#!/usr/bin/env python3
"""Bakes TrueType fonts into Emuru `.fnt` glyph atlases (R8 coverage).

Layout (little endian):
  header  : "EFNT" u32 version, u32 pixel_size, i32 ascent, i32 descent,
            u32 line_height, u32 atlas_w, u32 atlas_h, u32 glyph_count, 3x u32 0
  glyphs  : glyph_count x {u32 codepoint, u16 x, y, w, h, i16 left, top, f32 advance}
            sorted by codepoint; `top` is the distance from baseline up to the
            bitmap's first row.
  pixels  : atlas_w * atlas_h bytes of coverage

Usage: bake_font.py OUTPUT_DIR   (bakes the system font set)
"""
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

TTF = "/usr/share/fonts/TTF"
UI = {
    "regular": f"{TTF}/OpenSans-Regular.ttf",
    "semibold": f"{TTF}/OpenSans-SemiBold.ttf",
    "light": f"{TTF}/OpenSans-Light.ttf",
    "bold": f"{TTF}/OpenSans-Bold.ttf",
}
MONO = f"{TTF}/JetBrainsMonoNLNerdFontMono-Regular.ttf"
MONO_BOLD = f"{TTF}/JetBrainsMonoNLNerdFontMono-Bold.ttf"
ICONS = f"{TTF}/MaterialSymbolsOutlined[FILL,GRAD,opsz,wght].ttf"

TEXT_SET = (
    list(range(0x20, 0x7F))
    + list(range(0xA0, 0x100))
    + [0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x20AC, 0x2122,
       0x2190, 0x2191, 0x2192, 0x2193, 0x2713, 0x2715, 0x00B7]
)
MONO_SET = TEXT_SET + list(range(0x2500, 0x2580)) + list(range(0x2580, 0x25A0))

ICON_NAMES = [
    "folder", "folder_open", "description", "terminal", "edit_note", "calculate", "deployed_code",
    "view_in_ar", "play_circle", "movie", "settings", "monitoring", "school", "search", "wifi",
    "volume_up", "battery_full", "minimize", "crop_square", "close", "filter_none", "grid_view",
    "power_settings_new", "person", "home", "arrow_back", "arrow_forward", "arrow_upward",
    "chevron_right", "keyboard_arrow_up", "notifications", "chat", "image", "music_note",
    "desktop_windows", "apps", "info", "memory", "speed", "save", "add", "refresh", "delete",
    "content_copy", "lock", "language", "storage", "developer_board", "sports_esports",
    "palette", "brush", "schedule", "timer", "calendar_month", "photo_library", "videocam", "pause", "play_arrow", "skip_next",
    "skip_previous", "check", "expand_more", "chat_bubble", "web", "dashboard",
]

# (name, path, sizes, codepoints, coverage gamma)
def jobs():
    out = []
    for size in (12, 13, 14, 15, 16, 18, 20, 24, 28, 34, 46, 64):
        out.append((f"ui-regular-{size}", UI["regular"], size, TEXT_SET, 0.85))
    for size in (13, 14, 15, 16, 18, 20, 24, 28, 34):
        out.append((f"ui-semibold-{size}", UI["semibold"], size, TEXT_SET, 0.85))
    for size in (20, 28, 42, 64, 96):
        out.append((f"ui-light-{size}", UI["light"], size, TEXT_SET, 0.85))
    for size in (24, 32, 48, 72):
        out.append((f"ui-bold-{size}", UI["bold"], size, TEXT_SET, 0.9))
    for size in (13, 14, 15, 16, 18, 20, 24):
        out.append((f"mono-{size}", MONO, size, MONO_SET, 0.85))
        out.append((f"mono-bold-{size}", MONO_BOLD, size, MONO_SET, 0.85))
    return out


def icon_codepoints():
    from fontTools.ttLib import TTFont
    font = TTFont(ICONS)
    cmap = font.getBestCmap()
    first = {}
    for codepoint, glyph in cmap.items():
        first.setdefault(glyph, codepoint)
    found = {}
    for name in ICON_NAMES:
        if name in first:
            found[name] = first[name]
    return found


def bake(name, path, size, codepoints, gamma, out_dir, variation=None):
    font = ImageFont.truetype(path, size)
    if variation:
        font.set_variation_by_axes(variation)
    ascent, descent = font.getmetrics()
    glyphs = []
    for cp in sorted(set(codepoints)):
        ch = chr(cp)
        try:
            bbox = font.getbbox(ch, anchor="ls")
        except Exception:
            continue
        advance = font.getlength(ch)
        x0, y0, x1, y1 = bbox
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        mask = None
        if w and h:
            image = Image.new("L", (w + 2, h + 2), 0)
            ImageDraw.Draw(image).text((1 - x0, 1 - y0), ch, font=font, fill=255, anchor="ls")
            if gamma != 1.0:
                image = image.point(lambda v: int(255 * ((v / 255.0) ** gamma) + 0.5))
            mask = image
            w, h = image.size
            x0 -= 1
            y0 -= 1
        glyphs.append([cp, mask, w, h, x0, -y0, advance])
    # Shelf packing.
    atlas_w = 1024 if size <= 34 else 2048
    x = y = row_h = 0
    for glyph in glyphs:
        w, h = glyph[2], glyph[3]
        if x + w + 1 > atlas_w:
            x, y, row_h = 0, y + row_h + 1, 0
        glyph.append((x, y))
        x += w + 1
        row_h = max(row_h, h)
    atlas_h = y + row_h + 1
    atlas = Image.new("L", (atlas_w, atlas_h), 0)
    for glyph in glyphs:
        if glyph[1] is not None:
            atlas.paste(glyph[1], glyph[7])
    line_height = int(round((ascent + descent) * 1.0))
    data = bytearray()
    data += struct.pack("<4sIIiiIIII3I", b"EFNT", 1, size, ascent, descent, line_height,
                        atlas_w, atlas_h, len(glyphs), 0, 0, 0)
    for cp, _mask, w, h, left, top, advance, (gx, gy) in glyphs:
        data += struct.pack("<IHHHHhhf", cp, gx, gy, w, h, int(left), int(top), float(advance))
    data += atlas.tobytes()
    with open(os.path.join(out_dir, f"{name}.fnt"), "wb") as handle:
        handle.write(data)
    return len(data)


def main():
    out_dir = sys.argv[1]
    os.makedirs(out_dir, exist_ok=True)
    total = 0
    for name, path, size, cps, gamma in jobs():
        total += bake(name, path, size, cps, gamma, out_dir)
    icons = icon_codepoints()
    with open(os.path.join(out_dir, "icons.txt"), "w") as handle:
        for name, cp in icons.items():
            handle.write(f"{name} {cp:#x}\n")
    for size in (16, 18, 20, 24, 32, 40, 48, 64):
        # FILL, GRAD, opsz, wght: light outlined icons in the Fluent spirit.
        total += bake(f"icons-{size}", ICONS, size, list(icons.values()), 1.0, out_dir,
                      variation=[0, 0, max(20, min(48, size)), 300])
        total += bake(f"icons-fill-{size}", ICONS, size, list(icons.values()), 1.0, out_dir,
                      variation=[1, 0, max(20, min(48, size)), 400])
    print(f"baked fonts: {total / 1024:.0f} KiB into {out_dir}")


if __name__ == "__main__":
    main()
