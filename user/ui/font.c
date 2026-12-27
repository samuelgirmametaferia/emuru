/* SDF font families (ESDF v2, tools/bake_sdf.py). One atlas per family; each
 * (family, size) pair is a lightweight view with scaled metrics. */
#include "ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct __attribute__((packed)) {
    char magic[4];
    uint32_t version, base_px, spread;
    float ascent, descent, line_gap;
    uint32_t atlas_w, atlas_h, glyph_count, kern_count;
} esdf_header;

typedef struct __attribute__((packed)) {
    uint32_t codepoint;
    uint16_t x, y, w, h;
    float left, top, advance;
} esdf_glyph;

typedef struct { uint32_t a, b; float adjust; } esdf_kern;

typedef struct ui_family {
    char file[48];
    esdf_header header;
    esdf_glyph *glyphs;
    esdf_kern *kerns;
    rl_image atlas;
} ui_family;

#define MAX_FAMILIES 16
#define MAX_VIEWS 64
static ui_family families[MAX_FAMILIES];
static int family_count;
static struct { ui_family *family; int size; ui_font font; } views[MAX_VIEWS];
static int view_count;

static ui_family *family_load(const char *file) {
    for (int i = 0; i < family_count; ++i)
        if (!strcmp(families[i].file, file)) return &families[i];
    if (family_count >= MAX_FAMILIES) return 0;
    char path[96];
    snprintf(path, sizeof(path), "/system/fonts/%s.sdf", file);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    ui_family *fam = &families[family_count];
    memset(fam, 0, sizeof(*fam));
    if (fread(&fam->header, sizeof(esdf_header), 1, f) != 1 || memcmp(fam->header.magic, "ESDF", 4) ||
        fam->header.version != 2) { fclose(f); return 0; }
    esdf_header *h = &fam->header;
    fam->glyphs = malloc(h->glyph_count * sizeof(esdf_glyph));
    fam->kerns = h->kern_count ? malloc(h->kern_count * sizeof(esdf_kern)) : 0;
    if (fread(fam->glyphs, sizeof(esdf_glyph), h->glyph_count, f) != h->glyph_count) { fclose(f); return 0; }
    if (h->kern_count && fread(fam->kerns, sizeof(esdf_kern), h->kern_count, f) != h->kern_count) { fclose(f); return 0; }
    rl_image_info image;
    if (rl_image_create(h->atlas_w, h->atlas_h, RL_FORMAT_R8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &image)) { fclose(f); return 0; }
    size_t bytes = (size_t)h->atlas_w * h->atlas_h;
    size_t got = fread(image.pixels, 1, bytes, f);
    fclose(f);
    if (got != bytes) return 0;
    rl_upload(image.handle, 0, 0, 0, 0);
    fam->atlas = image.handle;
    snprintf(fam->file, sizeof(fam->file), "%s", file);
    family_count++;
    return fam;
}

static const char *resolve(const char *name) {
    const ui_theme *t = ui_theme_get();
    if (!strcmp(name, "ui") || !strcmp(name, "ui-regular")) return t->font_ui;
    if (!strcmp(name, "ui-bold") || !strcmp(name, "ui-semibold")) return t->font_ui_bold;
    if (!strcmp(name, "display") || !strcmp(name, "ui-light")) return t->font_display;
    if (!strcmp(name, "mono")) return t->font_mono;
    if (!strcmp(name, "mono-bold")) return t->font_mono_bold;
    if (!strcmp(name, "icons")) return t->font_icons;
    return name; /* a raw family file name */
}

ui_font *ui_font_get(const char *name, int size) {
    const char *file = resolve(name);
    ui_family *fam = family_load(file);
    /* A theme may name a font the build did not have. Text is then set in one
     * that is always baked; icons have no stand-in. */
    if (!fam && strcmp(file, ui_theme_get()->font_icons))
        fam = family_load(strstr(file, "mono") ? "geist-mono" : "instrument-sans");
    if (!fam) return 0;
    for (int i = 0; i < view_count; ++i)
        if (views[i].family == fam && views[i].size == size) return &views[i].font;
    if (view_count >= MAX_VIEWS) return 0;
    float s = (float)size / (float)fam->header.base_px;
    ui_font *font = &views[view_count].font;
    views[view_count].family = fam;
    views[view_count].size = size;
    font->size = size;
    font->scale = s;
    font->ascent = (int)(fam->header.ascent * s + 0.5f);
    font->descent = (int)(fam->header.descent * s + 0.5f);
    font->line_height = font->ascent + font->descent;
    font->sharpness = 2.0f * (float)fam->header.spread * s;
    font->atlas_width = fam->header.atlas_w;
    font->atlas_height = fam->header.atlas_h;
    font->atlas = fam->atlas;
    font->family = fam;
    view_count++;
    return font;
}

const ui_glyph *ui_font_glyph(const ui_font *font, uint32_t cp) {
    if (!font) return 0;
    const ui_family *fam = font->family;
    uint32_t lo = 0, hi = fam->header.glyph_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        uint32_t c = fam->glyphs[mid].codepoint;
        if (c == cp) {
            static ui_glyph ring[4];
            static int next;
            ui_glyph *g = &ring[next++ & 3];
            const esdf_glyph *src = &fam->glyphs[mid];
            float s = font->scale;
            g->codepoint = src->codepoint;
            g->x = src->x; g->y = src->y; g->w = src->w; g->h = src->h;
            g->left = src->left * s;
            g->top = src->top * s;
            g->advance = src->advance * s;
            g->dw = src->w * s;
            g->dh = src->h * s;
            return g;
        }
        if (c < cp) lo = mid + 1; else hi = mid;
    }
    return 0;
}

float ui_font_kerning(const ui_font *font, uint32_t a, uint32_t b) {
    const ui_family *fam = font->family;
    uint32_t lo = 0, hi = fam->header.kern_count;
    while (lo < hi) {   /* table is sorted by (a, b) */
        uint32_t mid = (lo + hi) / 2;
        const esdf_kern *k = &fam->kerns[mid];
        if (k->a == a && k->b == b) return k->adjust * font->scale;
        if (k->a < a || (k->a == a && k->b < b)) lo = mid + 1; else hi = mid;
    }
    return 0;
}

float ui_text_width_n(const ui_font *font, const char *s, size_t bytes) {
    if (!font) return 0;
    const char *end = s + bytes;
    float w = 0;
    uint32_t prev = 0;
    while (s < end && *s) {
        uint32_t cp = ui_utf8_next(&s);
        const ui_glyph *g = ui_font_glyph(font, cp);
        if (!g) { cp = '?'; g = ui_font_glyph(font, cp); }
        if (!g) continue;
        if (prev) w += ui_font_kerning(font, prev, cp);
        w += g->advance;
        prev = cp;
    }
    return w;
}

float ui_text_width(const ui_font *font, const char *s) { return ui_text_width_n(font, s, strlen(s)); }
