#include "ui.h"
#include <string.h>

int ui_button(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, const char *label, int primary) {
    int over = ui_inside(app, r);
    int clicked = 0;
    if (over && app->mouse_pressed) app->active = id;
    if (app->active == id && app->mouse_released) { clicked = over; app->active = 0; }
    uint32_t fill = primary ? UI_ACCENT : 0xffcccccc;
    uint32_t text = primary ? UI_WHITE : UI_BLACK;
    if (app->active == id && over) fill = primary ? UI_ACCENT_DARK : 0xff999999;
    else if (over) fill = primary ? 0xff1a86d9 : 0xffdadada;
    ui_fill(g, r.x, r.y, r.w, r.h, fill);
    if (over && !primary) ui_border(g, r.x, r.y, r.w, r.h, 2, 0xff7a7a7a);
    ui_text_box(g, ui_font_get("ui-regular", 15), r, 1, text, label);
    return clicked;
}

int ui_icon_button(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, uint32_t icon, uint32_t color) {
    int over = ui_inside(app, r);
    int clicked = 0;
    if (over && app->mouse_pressed) app->active = id;
    if (app->active == id && app->mouse_released) { clicked = over; app->active = 0; }
    if (over) ui_fill(g, r.x, r.y, r.w, r.h, app->active == id ? 0x30000000 : 0x18000000);
    ui_icon(g, ui_font_get("icons", 20), icon, r, color);
    return clicked;
}

int ui_text_field(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, char *text, size_t capacity,
                  const char *placeholder) {
    int over = ui_inside(app, r);
    if (app->mouse_pressed) app->keyboard_focus = over ? id : (app->keyboard_focus == id ? 0 : app->keyboard_focus);
    int focused = app->keyboard_focus == id;
    int submitted = 0;
    if (focused) {
        size_t length = strlen(text);
        for (int i = 0; i < app->typed_count; ++i) {
            uint32_t c = app->typed[i];
            if (c >= 32 && c < 127 && length + 1 < capacity) { text[length++] = (char)c; text[length] = 0; }
        }
        if (app->key_pressed == EMURU_KEY_BACKSPACE && length) text[--length] = 0;
        if (app->key_pressed == EMURU_KEY_ENTER) submitted = 1;
    }
    ui_fill(g, r.x, r.y, r.w, r.h, UI_WHITE);
    ui_border(g, r.x, r.y, r.w, r.h, focused ? 2 : 1, focused ? UI_ACCENT : (over ? 0xff333333 : 0xff7a7a7a));
    ui_font *font = ui_font_get("ui-regular", 15);
    ui_rect inner = { r.x + 10, r.y, r.w - 20, r.h };
    ui_clip_push(g, inner.x, inner.y, inner.w, inner.h);
    if (!*text && placeholder) ui_text_box(g, font, inner, 0, 0xff767676, placeholder);
    else ui_text_box(g, font, inner, 0, UI_BLACK, text);
    if (focused && font) {
        float caret = inner.x + ui_text_width(font, text) + 1;
        ui_fill(g, caret, r.y + 7, 1, r.h - 14, UI_BLACK);
    }
    ui_clip_pop(g);
    return submitted;
}

int ui_scrollbar(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect track, float *offset, float content, float view) {
    if (content <= view) { *offset = 0; return 0; }
    float max = content - view;
    if (*offset > max) *offset = max;
    if (*offset < 0) *offset = 0;
    float thumb_h = track.h * view / content;
    if (thumb_h < 24) thumb_h = 24;
    float thumb_y = track.y + (track.h - thumb_h) * (*offset / max);
    ui_rect thumb = { track.x, thumb_y, track.w, thumb_h };
    int over = ui_inside(app, track);
    if (over && app->mouse_pressed) app->active = id;
    if (app->active == id && app->mouse_down) {
        float t = (app->mouse_y - track.y - thumb_h * 0.5f) / (track.h - thumb_h);
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        *offset = t * max;
    }
    ui_fill(g, track.x, track.y, track.w, track.h, over || app->active == id ? 0xfff0f0f0 : 0x00000000);
    ui_round(g, thumb.x + (over ? 2 : 4), thumb.y + 2, over ? track.w - 4 : track.w - 8, thumb.h - 4,
             over ? 4 : 2, app->active == id ? 0xff606060 : 0xffa0a0a0);
    return app->active == id;
}
