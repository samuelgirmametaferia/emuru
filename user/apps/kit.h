/* kit.h — shared look-and-feel for the stock apps (header only).
 *
 * Apps built on kit draw with the active rice's semantic tokens instead of the
 * legacy light palette, so every rice (light or dark) gets correct contrast
 * without relying on the colour remapper. Layout sits on an 8px grid:
 *   KIT_PAD (16) outer padding, KIT_GAP (8) between controls, KIT_ROW (32)
 *   control / list-row height. Type sizes: body 14, small 12, title 24.
 */
#ifndef EMURU_KIT_H
#define EMURU_KIT_H
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../ui/ui.h"

#define KIT_PAD 16
#define KIT_GAP 8
#define KIT_ROW 32

typedef struct {
    uint32_t bg, surface, panel, text, dim, faint, border, accent, accent_text, hover, press, sel, danger, ok, warn;
    int dark;
    float radius;
    ui_font *body, *small, *bold, *title, *mono, *icons, *icons_big;
} kit_style;
static kit_style K;

static inline uint32_t kit_mix(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0xff000000u;
    for (int s = 0; s <= 16; s += 8) {
        float ca = (float)((a >> s) & 0xff), cb = (float)((b >> s) & 0xff);
        out |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << s;
    }
    return out;
}

/* Call once after ui_app_init. Turns the legacy remapper off: kit draws only
 * semantic colours, so nothing is recoloured twice. */
static inline void kit_init(void) {
    const ui_theme *t = ui_theme_get();
    ui_theme_remap(0);
    K.dark = t->dark;
    K.bg = t->bg; K.surface = t->surface; K.panel = t->panel; K.text = t->text; K.dim = t->dim;
    K.border = t->border; K.accent = t->accent; K.accent_text = t->accent_text; K.hover = t->hover;
    K.danger = t->danger; K.ok = t->ok; K.warn = t->warn;
    K.faint = kit_mix(t->dim, t->bg, 0.45f);
    K.press = kit_mix(t->hover, t->accent, 0.25f);
    K.sel = kit_mix(t->bg, t->accent, K.dark ? 0.28f : 0.22f);
    K.radius = t->radius;
    K.body = ui_font_get("ui", 14);
    K.small = ui_font_get("ui", 12);
    K.bold = ui_font_get("ui-bold", 14);
    K.title = ui_font_get("display", 24);
    K.mono = ui_font_get("mono", 14);
    K.icons = ui_font_get("icons", 20);
    K.icons_big = ui_font_get("icons", 24);
}

static inline float kit_minf(float a, float b) { return a < b ? a : b; }
static inline float kit_maxf(float a, float b) { return a > b ? a : b; }
static inline float kit_clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline void kit_box(ui_gfx *g, ui_rect r, uint32_t color) {
    if (K.radius > 0.5f) ui_round(g, r.x, r.y, r.w, r.h, K.radius, color);
    else ui_fill(g, r.x, r.y, r.w, r.h, color);
}

/* Text clipped to `box` with a trailing ellipsis; vertically centred. */
static inline void kit_label(ui_gfx *g, ui_font *font, ui_rect box, int align, uint32_t color, const char *s) {
    if (!font || box.w <= 0) return;
    float w = ui_text_width(font, s);
    if (w <= box.w) { ui_text_box(g, font, box, align, color, s); return; }
    char buf[256];
    size_t n = strlen(s);
    if (n > sizeof(buf) - 4) n = sizeof(buf) - 4;
    float dots = ui_text_width(font, "...");
    while (n > 0 && ui_text_width_n(font, s, n) + dots > box.w) {
        n--;
        while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80) n--;   /* stay on a UTF-8 boundary */
    }
    memcpy(buf, s, n);
    strcpy(buf + n, "...");
    ui_text_box(g, font, box, 0, color, buf);
}

static inline void kit_separator(ui_gfx *g, float x, float y, float w) { ui_fill(g, x, y, w, 1, K.border); }

/* ---- buttons -------------------------------------------------------------- */
enum { KIT_BUTTON = 0, KIT_PRIMARY = 1, KIT_FLAT = 2 };

/* Returns 1 on click. Hover, pressed and disabled states; `on` marks a
 * toggled-on flat button. */
static inline int kit_button_ex(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, const char *label,
                                uint32_t icon, int kind, int enabled, int on) {
    int over = enabled && ui_inside(app, r);
    int clicked = 0;
    if (over && app->mouse_pressed) app->active = id;
    int pressed = enabled && app->active == id && app->mouse_down && over;
    if (app->active == id && app->mouse_released) { clicked = over && enabled; app->active = 0; }
    uint32_t fill, text, edge = 0;
    if (kind == KIT_PRIMARY) {
        fill = pressed ? kit_mix(K.accent, K.bg, 0.35f) : over ? kit_mix(K.accent, K.text, 0.15f) : K.accent;
        text = K.accent_text;
        if (!enabled) { fill = kit_mix(K.surface, K.border, 0.5f); text = K.faint; }
    } else {
        fill = on ? K.sel : kind == KIT_FLAT ? 0 : K.surface;
        if (pressed) fill = K.press; else if (over) fill = K.hover;
        text = enabled ? K.text : K.faint;
        if (kind == KIT_BUTTON) edge = over ? K.dim : K.border;
        if (on && !pressed && !over) edge = K.accent;
    }
    if (fill) kit_box(g, r, fill);
    if (edge) ui_border(g, r.x, r.y, r.w, r.h, 1, edge);
    if (icon && label && label[0]) {
        float lw = ui_text_width(K.body, label), total = 20 + 6 + lw;
        float x = r.x + (r.w - total) * 0.5f;
        if (x < r.x + 6) x = r.x + 6;
        ui_icon(g, K.icons, icon, (ui_rect){ x, r.y, 20, r.h }, text);
        kit_label(g, K.body, (ui_rect){ x + 26, r.y, r.x + r.w - x - 30, r.h }, 0, text, label);
    } else if (icon) {
        ui_icon(g, K.icons, icon, r, text);
    } else if (label) {
        kit_label(g, K.body, (ui_rect){ r.x + 6, r.y, r.w - 12, r.h }, 1, text, label);
    }
    return clicked;
}
static inline int kit_button(ui_app *a, ui_gfx *g, uintptr_t id, ui_rect r, const char *label, int kind) {
    return kit_button_ex(a, g, id, r, label, 0, kind, 1, 0);
}
static inline int kit_icon_button(ui_app *a, ui_gfx *g, uintptr_t id, ui_rect r, uint32_t icon, int enabled, int on) {
    return kit_button_ex(a, g, id, r, 0, icon, KIT_FLAT, enabled, on);
}

/* ---- single line text field ------------------------------------------------ */
/* Returns 1 when Enter was pressed, -1 on Escape. The field takes the keyboard
 * focus on click; `force_focus` keeps it focused (dialogs). The caller must
 * keep a caret-blink redraw interval running while it is focused. */
static inline int kit_field_ex(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, char *text, size_t capacity,
                               const char *placeholder, int force_focus, int secret) {
    int over = ui_inside(app, r);
    if (force_focus) app->keyboard_focus = id;
    else if (app->mouse_pressed) app->keyboard_focus = over ? id : (app->keyboard_focus == id ? 0 : app->keyboard_focus);
    int focused = app->keyboard_focus == id;
    int result = 0, all = 0;
    size_t caret = strlen(text);
    ui_rect inner = { r.x + 8, r.y, r.w - 16, r.h };
    /* Secret fields show one dot per character and never the text. */
    char dots[3 * 64 + 1];
    const char *shown = text;
    if (secret) {
        size_t n = strlen(text), k = 0;
        for (size_t i = 0; i < n && k + 3 < sizeof(dots); ++i) { dots[k++] = '\xe2'; dots[k++] = '\x80'; dots[k++] = '\xa2'; }
        dots[k] = 0;
        shown = dots;
    }
    float tw = ui_text_width(K.body, shown);
    float shift = tw > inner.w - 2 ? tw - (inner.w - 2) : 0;     /* keep the end in view */
    if (focused) {
        float click = over && app->mouse_pressed ? (float)app->mouse_x - (inner.x - shift) : -1;
        caret = ui_line_edit(app, id, text, capacity, secret, K.body, click, &all);
        if (app->key_pressed == EMURU_KEY_ENTER || app->key_pressed == EMURU_KEY_KPENTER) result = 1;
        if (app->key_pressed == EMURU_KEY_ESC) result = -1;
        if (secret) {
            size_t n = strlen(text), k = 0;
            for (size_t i = 0; i < n && k + 3 < sizeof(dots); ++i) { dots[k++] = '\xe2'; dots[k++] = '\x80'; dots[k++] = '\xa2'; }
            dots[k] = 0;
        }
        tw = ui_text_width(K.body, shown);
        shift = tw > inner.w - 2 ? tw - (inner.w - 2) : 0;
    }
    size_t caret_bytes = secret ? caret * 3 : caret;
    if (caret_bytes > strlen(shown)) caret_bytes = strlen(shown);
    float caret_w = ui_text_width_n(K.body, shown, caret_bytes);
    if (caret_w - shift < 0) shift = caret_w;                    /* caret moved left out of view */
    kit_box(g, r, K.bg);
    ui_border(g, r.x, r.y, r.w, r.h, 1, focused ? K.accent : (over ? K.dim : K.border));
    ui_clip_push(g, inner.x, inner.y, inner.w, inner.h);
    if (focused && all) ui_fill(g, inner.x - shift, r.y + 6, tw + 2, r.h - 12, (K.accent & 0x00ffffff) | 0x60000000);
    if (!*text && placeholder) ui_text_box(g, K.body, inner, 0, K.faint, placeholder);
    else ui_text_box(g, K.body, (ui_rect){ inner.x - shift, inner.y, inner.w + shift, inner.h }, 0, K.text, shown);
    if (focused && !all && ((emuru_time_us() / 530000) & 1) == 0)
        ui_fill(g, inner.x + caret_w - shift + 1, r.y + 7, 1, r.h - 14, K.text);
    ui_clip_pop(g);
    return result;
}

static inline int kit_field(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, char *text, size_t capacity,
                            const char *placeholder, int force_focus) {
    return kit_field_ex(app, g, id, r, text, capacity, placeholder, force_focus, 0);
}

/* ---- scrollbar ----------------------------------------------------------- */
/* Vertical scrollbar in `track` (typically 12px wide). Draws nothing when the
 * content fits. Dragging keeps the grab point under the pointer; clicking the
 * track pages. Returns 1 while dragging. */
static inline int kit_scrollbar(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect track, float *offset,
                                float content, float view) {
    if (content <= view + 0.5f) { *offset = 0; return 0; }
    float max = content - view;
    *offset = kit_clampf(*offset, 0, max);
    float thumb_h = kit_maxf(28, track.h * view / content);
    float span = track.h - thumb_h;
    float thumb_y = track.y + span * (*offset / max);
    int over = ui_inside(app, track);
    static float grab;
    if (over && app->mouse_pressed) {
        app->active = id;
        if (app->mouse_y >= thumb_y && app->mouse_y < thumb_y + thumb_h) grab = app->mouse_y - thumb_y;
        else { grab = thumb_h * 0.5f; }
    }
    if (app->active == id && app->mouse_down && span > 0) {
        float t = (app->mouse_y - track.y - grab) / span;
        *offset = kit_clampf(t, 0, 1) * max;
        thumb_y = track.y + span * (*offset / max);
    }
    int dragging = app->active == id;
    if (over || dragging) ui_fill(g, track.x, track.y, track.w, track.h, K.surface);
    float inset = (over || dragging) ? 2 : 4;
    ui_round(g, track.x + inset, thumb_y + 2, track.w - inset * 2, thumb_h - 4, (track.w - inset * 2) * 0.5f,
             dragging ? K.dim : kit_mix(K.border, K.dim, over ? 0.7f : 0.35f));
    return dragging;
}

/* ---- slider ----------------------------------------------------------------- */
/* Horizontal slider; value in [0,1]. Returns 1 when changed by the user. */
static inline int kit_slider(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, float *value) {
    float cy = r.y + r.h * 0.5f;
    ui_rect hit = { r.x - 8, r.y, r.w + 16, r.h };
    int over = ui_inside(app, hit);
    int changed = 0;
    if (over && app->mouse_pressed) app->active = id;
    if (app->active == id && app->mouse_down) {
        float v = kit_clampf((app->mouse_x - r.x) / r.w, 0, 1);
        if (v != *value) { *value = v; changed = 1; }
    }
    int drag = app->active == id;
    ui_round(g, r.x, cy - 2, r.w, 4, 2, K.border);
    ui_round(g, r.x, cy - 2, r.w * *value, 4, 2, K.accent);
    ui_circle(g, r.x + r.w * *value, cy, (over || drag) ? 8 : 7, drag ? kit_mix(K.accent, K.text, 0.2f) : K.accent);
    return changed;
}

/* ---- toggle ----------------------------------------------------------------- */
static inline int kit_toggle(ui_app *app, ui_gfx *g, uintptr_t id, float x, float y, int *on) {
    ui_rect r = { x, y, 40, 20 };
    int over = ui_inside(app, r);
    int clicked = 0;
    if (over && app->mouse_pressed) app->active = id;
    if (app->active == id && app->mouse_released) { if (over) { *on = !*on; clicked = 1; } app->active = 0; }
    ui_round(g, r.x, r.y, r.w, r.h, 10, *on ? K.accent : (over ? K.dim : K.border));
    ui_circle(g, *on ? r.x + r.w - 10 : r.x + 10, r.y + 10, 7, *on ? K.accent_text : K.bg);
    return clicked;
}

/* ---- list row ----------------------------------------------------------------- */
static inline void kit_row_bg(ui_gfx *g, ui_rect r, int selected, int hover, int alt) {
    if (selected) ui_fill(g, r.x, r.y, r.w, r.h, K.sel);
    else if (hover) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
    else if (alt) ui_fill(g, r.x, r.y, r.w, r.h, kit_mix(K.bg, K.surface, 0.5f));
    if (selected) ui_fill(g, r.x, r.y, 2, r.h, K.accent);
}

/* ---- input gating ----------------------------------------------------------- */
/* Hide the pointer from the widgets drawn underneath a modal dialog. */
typedef struct { int x, y, pressed, released, down, right, wheel, dbl; } kit_input;
static inline kit_input kit_input_block(ui_app *a) {
    kit_input s = { a->mouse_x, a->mouse_y, a->mouse_pressed, a->mouse_released, a->mouse_down,
                    a->right_pressed, a->wheel, a->double_click };
    a->mouse_x = a->mouse_y = -10000;
    a->mouse_pressed = a->mouse_released = a->mouse_down = a->right_pressed = a->wheel = a->double_click = 0;
    return s;
}
static inline void kit_input_restore(ui_app *a, kit_input s) {
    a->mouse_x = s.x; a->mouse_y = s.y; a->mouse_pressed = s.pressed; a->mouse_released = s.released;
    a->mouse_down = s.down; a->right_pressed = s.right; a->wheel = s.wheel; a->double_click = s.dbl;
}

/* ---- modal ------------------------------------------------------------------- */
/* Dimmed backdrop + framed dialog box sized to fit the window; returns its rect. */
static inline ui_rect kit_modal(ui_app *app, ui_gfx *g, float want_w, float want_h) {
    float w = kit_minf(want_w, (float)app->width - 2 * KIT_PAD);
    float h = kit_minf(want_h, (float)app->height - 2 * KIT_PAD);
    if (w < 120) w = (float)app->width;
    if (h < 80) h = (float)app->height;
    ui_rect r = { floorf(((float)app->width - w) * 0.5f), floorf(((float)app->height - h) * 0.5f), w, h };
    ui_fill(g, 0, 0, (float)app->width, (float)app->height, UI_ALPHA(K.bg, 0xb0));
    ui_shadow(g, r.x, r.y + 4, r.w, r.h, 0, 20, 0x60000000);
    ui_fill(g, r.x, r.y, r.w, r.h, K.surface);
    ui_border(g, r.x, r.y, r.w, r.h, 1, K.border);
    return r;
}

static inline void kit_human_size(unsigned long long bytes, char *out, size_t n) {
    if (bytes < 1024) snprintf(out, n, "%llu B", bytes);
    else if (bytes < 1024 * 1024) snprintf(out, n, "%.1f KB", (double)bytes / 1024.0);
    else if (bytes < 1024ull * 1024 * 1024) snprintf(out, n, "%.1f MB", (double)bytes / 1048576.0);
    else snprintf(out, n, "%.1f GB", (double)bytes / 1073741824.0);
}

#endif
