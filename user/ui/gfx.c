#include "ui.h"
#include <emuru/object.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

enum { KIND_NONE = 0, KIND_SDF = 1, KIND_TEXTURE = 2, KIND_MASK = 3 };
#define FLOATS_PER_VERTEX 9

static rl_pipeline pipelines[4];
static int pipelines_ready;

static int make_pipeline(uint32_t fragment, rl_pipeline *out) {
    rl_pipeline_desc d;
    memset(&d, 0, sizeof(d));
    d.vertex_shader = RL_SHADER_VS_2D;
    d.fragment_shader = fragment;
    d.stride = FLOATS_PER_VERTEX * 4;
    d.attribute_count = 4;
    d.attributes[0] = (rl_vertex_attribute){ RL_FLOAT2, 0 };
    d.attributes[1] = (rl_vertex_attribute){ RL_FLOAT2, 8 };
    d.attributes[2] = (rl_vertex_attribute){ RL_UNORM8X4, 16 };
    d.attributes[3] = (rl_vertex_attribute){ RL_FLOAT4, 20 };
    d.topology = RL_TRIANGLES;
    d.blend = RL_BLEND_ALPHA;
    return rl_pipeline_create(&d, out);
}

int ui_gfx_init(ui_gfx *g) {
    memset(g, 0, sizeof(*g));
    rl_commands_init(&g->commands);
    if (!pipelines_ready) {
        if (make_pipeline(RL_SHADER_FS_SDF, &pipelines[KIND_SDF]) ||
            make_pipeline(RL_SHADER_FS_TEXTURE, &pipelines[KIND_TEXTURE]) ||
            make_pipeline(RL_SHADER_FS_SDF_TEXT, &pipelines[KIND_MASK]))
            return -1;
        pipelines_ready = 1;
    }
    return 0;
}

void ui_gfx_flush(ui_gfx *g) {
    if (!g->vertex_count) return;
    rl_cmd_pipeline(&g->commands, pipelines[g->batch_kind]);
    if (g->batch_kind != KIND_SDF)
        rl_cmd_texture(&g->commands, 0, g->batch_texture, RL_SAMPLER_LINEAR);
    rl_cmd_draw_inline(&g->commands, g->vertices, (uint32_t)g->vertex_count, FLOATS_PER_VERTEX * 4);
    g->vertex_count = 0;
}

static float *vertices(ui_gfx *g, int kind, rl_image texture, size_t count) {
    if (g->batch_kind != kind || (kind != KIND_SDF && g->batch_texture != texture)) {
        ui_gfx_flush(g);
        g->batch_kind = kind;
        g->batch_texture = texture;
    }
    if (g->vertex_count + count > g->vertex_capacity) {
        size_t capacity = g->vertex_capacity ? g->vertex_capacity * 2 : 8192;
        while (capacity < g->vertex_count + count) capacity *= 2;
        float *grown = realloc(g->vertices, capacity * FLOATS_PER_VERTEX * sizeof(float));
        if (!grown) { emuru_log("ui: vertex buffer of %zu vertices could not grow", capacity); return 0; }
        g->vertices = grown;
        g->vertex_capacity = capacity;
    }
    float *p = g->vertices + g->vertex_count * FLOATS_PER_VERTEX;
    g->vertex_count += count;
    return p;
}

/* Image tints are modulation factors, not palette colours: never remapped. */
static int no_remap;

static uint32_t rgba(uint32_t argb) {
    if (!no_remap) argb = ui_theme_color(argb);
    return ((argb >> 16) & 0xff) | (argb & 0xff00) | ((argb & 0xff) << 16) | (argb & 0xff000000u);
}

static void put(float *v, float x, float y, float u, float t, uint32_t color, const float params[4]) {
    union { uint32_t u; float f; } c = { rgba(color) };
    v[0] = x; v[1] = y; v[2] = u; v[3] = t; v[4] = c.f;
    v[5] = params[0]; v[6] = params[1]; v[7] = params[2]; v[8] = params[3];
}

void ui_gfx_begin(ui_gfx *g, rl_image target, uint32_t width, uint32_t height, int clear, uint32_t color) {
    g->target = target;
    g->width = width;
    g->height = height;
    g->clip_depth = 0;
    g->vertex_count = 0;
    g->batch_kind = KIND_NONE;
    rl_commands_reset(&g->commands);
    rl_cmd_begin_pass(&g->commands, target, 0, clear ? RL_CLEAR_COLOR : 0,
                      ((color >> 16) & 0xff) / 255.0f, ((color >> 8) & 0xff) / 255.0f,
                      (color & 0xff) / 255.0f, ((color >> 24) & 0xff) / 255.0f, 1.0f);
}

void ui_gfx_end(ui_gfx *g) {
    ui_gfx_flush(g);
    rl_cmd_end_pass(&g->commands);
    rl_submit(&g->commands);
}

static void apply_clip(ui_gfx *g) {
    ui_gfx_flush(g);
    if (!g->clip_depth) { rl_cmd_scissor(&g->commands, 0, 0, 0, 0); return; }
    ui_rect c = g->clips[g->clip_depth - 1];
    float x0 = c.x < 0 ? 0 : c.x, y0 = c.y < 0 ? 0 : c.y;
    float x1 = c.x + c.w, y1 = c.y + c.h;
    if (x1 > g->width) x1 = (float)g->width;
    if (y1 > g->height) y1 = (float)g->height;
    if (x1 <= x0 || y1 <= y0) { x0 = y0 = 0; x1 = y1 = 1; }
    rl_cmd_scissor(&g->commands, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
}

void ui_clip_push(ui_gfx *g, float x, float y, float w, float h) {
    if (g->clip_depth >= UI_CLIP_DEPTH) return;
    ui_rect r = { x, y, w, h };
    if (g->clip_depth) {
        ui_rect p = g->clips[g->clip_depth - 1];
        float x0 = fmaxf(r.x, p.x), y0 = fmaxf(r.y, p.y);
        float x1 = fminf(r.x + r.w, p.x + p.w), y1 = fminf(r.y + r.h, p.y + p.h);
        r = (ui_rect){ x0, y0, fmaxf(0, x1 - x0), fmaxf(0, y1 - y0) };
    }
    g->clips[g->clip_depth++] = r;
    apply_clip(g);
}

void ui_clip_pop(ui_gfx *g) {
    if (g->clip_depth) g->clip_depth--;
    apply_clip(g);
}

/* Signed-distance rounded rectangle; `soft` widens the edge (shadows). */
static void sdf(ui_gfx *g, float x, float y, float w, float h, float radius, float soft,
                uint32_t top, uint32_t bottom) {
    if (w <= 0 || h <= 0) return;
    float pad = soft < 1.0f ? 1.0f : soft;
    float x0 = x - pad, y0 = y - pad, x1 = x + w + pad, y1 = y + h + pad;
    float cx = x + w * 0.5f, cy = y + h * 0.5f;
    float r = radius;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;
    float params[4] = { w * 0.5f, h * 0.5f, r, soft < 1.0f ? 1.0f : soft };
    float *v = vertices(g, KIND_SDF, 0, 6);
    if (!v) return;
    put(v + 0, x0, y0, x0 - cx, y0 - cy, top, params);
    put(v + 9, x1, y0, x1 - cx, y0 - cy, top, params);
    put(v + 18, x1, y1, x1 - cx, y1 - cy, bottom, params);
    put(v + 27, x0, y0, x0 - cx, y0 - cy, top, params);
    put(v + 36, x1, y1, x1 - cx, y1 - cy, bottom, params);
    put(v + 45, x0, y1, x0 - cx, y1 - cy, bottom, params);
}

void ui_fill(ui_gfx *g, float x, float y, float w, float h, uint32_t c) { sdf(g, x, y, w, h, 0, 1, c, c); }
/* A square theme is square everywhere, whatever radius an app has in mind. */
static int square(void) { return ui_theme_get()->radius < 0.5f; }

void ui_round(ui_gfx *g, float x, float y, float w, float h, float r, uint32_t c) {
    if (square()) ui_fill(g, x, y, w, h, c);
    else sdf(g, x, y, w, h, r, 1, c, c);
}
void ui_shadow(ui_gfx *g, float x, float y, float w, float h, float r, float blur, uint32_t c) {
    if (square()) return;
    sdf(g, x, y, w, h, r + blur * 0.5f, blur, c, c);
}
void ui_gradient(ui_gfx *g, float x, float y, float w, float h, uint32_t top, uint32_t bottom) {
    sdf(g, x, y, w, h, 0, 1, top, bottom);
}
void ui_circle(ui_gfx *g, float cx, float cy, float radius, uint32_t c) {
    sdf(g, cx - radius, cy - radius, radius * 2, radius * 2, radius, 1, c, c);
}
void ui_border(ui_gfx *g, float x, float y, float w, float h, float t, uint32_t c) {
    ui_fill(g, x, y, w, t, c);
    ui_fill(g, x, y + h - t, w, t, c);
    ui_fill(g, x, y + t, t, h - 2 * t, c);
    ui_fill(g, x + w - t, y + t, t, h - 2 * t, c);
}

void ui_line(ui_gfx *g, float x0, float y0, float x1, float y1, float thickness, uint32_t c) {
    float dx = x1 - x0, dy = y1 - y0;
    float length = sqrtf(dx * dx + dy * dy);
    if (length < 0.001f) return;
    float ux = dx / length, uy = dy / length;  /* along */
    float nx = -uy, ny = ux;                   /* across */
    float half = thickness * 0.5f, pad = 1.0f;
    float hl = length * 0.5f + half, ht = half;
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    float params[4] = { hl, ht, half, 1.0f };
    float ex = hl + pad, ey = ht + pad;
    float corners[4][2] = { { -ex, -ey }, { ex, -ey }, { ex, ey }, { -ex, ey } };
    float px[4], py[4];
    for (int i = 0; i < 4; ++i) {
        px[i] = cx + ux * corners[i][0] + nx * corners[i][1];
        py[i] = cy + uy * corners[i][0] + ny * corners[i][1];
    }
    float *v = vertices(g, KIND_SDF, 0, 6);
    if (!v) return;
    int order[6] = { 0, 1, 2, 0, 2, 3 };
    for (int i = 0; i < 6; ++i)
        put(v + i * 9, px[order[i]], py[order[i]], corners[order[i]][0], corners[order[i]][1], c, params);
}

static void textured(ui_gfx *g, int kind, rl_image texture, float x0, float y0, float x1, float y1,
                     float u0, float v0, float u1, float v1, uint32_t c) {
    float params[4] = { 0, 0, 0, 0 };
    float *v = vertices(g, kind, texture, 6);
    if (!v) return;
    put(v + 0, x0, y0, u0, v0, c, params);
    put(v + 9, x1, y0, u1, v0, c, params);
    put(v + 18, x1, y1, u1, v1, c, params);
    put(v + 27, x0, y0, u0, v0, c, params);
    put(v + 36, x1, y1, u1, v1, c, params);
    put(v + 45, x0, y1, u0, v1, c, params);
}

void ui_image(ui_gfx *g, rl_image image, float iw, float ih, ui_rect s, ui_rect d, uint32_t tint) {
    no_remap = 1;
    textured(g, KIND_TEXTURE, image, d.x, d.y, d.x + d.w, d.y + d.h,
             s.x / iw, s.y / ih, (s.x + s.w) / iw, (s.y + s.h) / ih, tint);
    no_remap = 0;
}

/* ---- text (SDF) ---------------------------------------------------------- */
uint32_t ui_utf8_next(const char **cursor) {
    const unsigned char *s = (const unsigned char *)*cursor;
    uint32_t c = s[0];
    int n = 1;
    if (c >= 0xf0 && s[1] && s[2] && s[3]) { c = ((c & 7) << 18) | ((s[1] & 63) << 12) | ((s[2] & 63) << 6) | (s[3] & 63); n = 4; }
    else if (c >= 0xe0 && s[1] && s[2]) { c = ((c & 15) << 12) | ((s[1] & 63) << 6) | (s[2] & 63); n = 3; }
    else if (c >= 0xc0 && s[1]) { c = ((c & 31) << 6) | (s[1] & 63); n = 2; }
    *cursor += n;
    return c;
}

/* Quad for one glyph whose pen origin is (x, baseline). */
static void sdf_quad(ui_gfx *g, const ui_font *font, const ui_glyph *gl, float x0, float y0, uint32_t color) {
    float x1 = x0 + gl->dw, y1 = y0 + gl->dh;
    float aw = (float)font->atlas_width, ah = (float)font->atlas_height;
    float params[4] = { font->sharpness, ui_theme_get()->text_bias, 0, 0 };
    float u0 = gl->x / aw, v0 = gl->y / ah, u1 = (gl->x + gl->w) / aw, v1 = (gl->y + gl->h) / ah;
    float *v = vertices(g, KIND_MASK, font->atlas, 6);
    if (!v) return;
    put(v + 0, x0, y0, u0, v0, color, params);
    put(v + 9, x1, y0, u1, v0, color, params);
    put(v + 18, x1, y1, u1, v1, color, params);
    put(v + 27, x0, y0, u0, v0, color, params);
    put(v + 36, x1, y1, u1, v1, color, params);
    put(v + 45, x0, y1, u0, v1, color, params);
}

void ui_glyph_draw(ui_gfx *g, const ui_font *font, uint32_t cp, float x, float y, uint32_t color) {
    const ui_glyph *gl = ui_font_glyph(font, cp);
    if (!gl || !gl->w) return;
    float baseline = floorf(y + font->ascent + 0.5f);
    sdf_quad(g, font, gl, x + gl->left, baseline - gl->top, color);
}

float ui_text_n(ui_gfx *g, const ui_font *font, float x, float y, uint32_t color, const char *s, size_t bytes) {
    if (!font) return 0;
    const char *end = s + bytes;
    float start = x, baseline = floorf(y + font->ascent + 0.5f);
    uint32_t prev = 0;
    while (s < end && *s) {
        uint32_t cp = ui_utf8_next(&s);
        const ui_glyph *gl = ui_font_glyph(font, cp);
        if (!gl) { cp = cp < 32 ? ' ' : '?'; gl = ui_font_glyph(font, cp); }
        if (!gl) continue;
        if (prev) x += ui_font_kerning(font, prev, cp);
        if (gl->w) sdf_quad(g, font, gl, x + gl->left, baseline - gl->top, color);
        x += gl->advance;
        prev = cp;
    }
    return x - start;
}

float ui_text(ui_gfx *g, const ui_font *font, float x, float y, uint32_t color, const char *s) {
    return ui_text_n(g, font, x, y, color, s, strlen(s));
}

void ui_text_box(ui_gfx *g, const ui_font *font, ui_rect box, int align, uint32_t color, const char *s) {
    if (!font) return;
    float w = ui_text_width(font, s);
    float x = align == 0 ? box.x : align == 1 ? box.x + (box.w - w) * 0.5f : box.x + box.w - w;
    float y = box.y + (box.h - (font->ascent + font->descent)) * 0.5f;
    ui_text(g, font, x, floorf(y), color, s);
}

void ui_icon(ui_gfx *g, const ui_font *icons, uint32_t cp, ui_rect box, uint32_t color) {
    if (!icons) return;
    const ui_glyph *gl = ui_font_glyph(icons, cp);
    if (!gl || !gl->w) return;
    /* Centre the glyph quad (SDF padding is symmetric) in the box. */
    sdf_quad(g, icons, gl, box.x + (box.w - gl->dw) * 0.5f, box.y + (box.h - gl->dh) * 0.5f, color);
}
