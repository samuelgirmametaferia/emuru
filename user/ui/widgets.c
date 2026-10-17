#include "ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>

#define UI_CLIPBOARD "/home/system/.clipboard"

const char *ui_home(void) {
    const char *home = getenv("HOME");
    return home && home[0] == '/' ? home : "/home/system";
}

void ui_home_path(char *out, size_t size, const char *relative) {
    snprintf(out, size, "%s/%s", ui_home(), relative);
}

int ui_clipboard_put(const char *data, size_t n) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), UI_CLIPBOARD,
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) return -1;
    long w = n ? emuru_file_write(f, 0, data, n) : 0;
    emuru_object_close(f.token);
    return w == (long)n ? 0 : -1;
}

int ui_notify(const char *app, const char *title, const char *body) {
    static unsigned sequence;
    char path[96], text[512];
    emuru_namespace_create_directory(emuru_root_namespace(), "/home/system/.notifications");
    /* Zero-padded time first, so names sort in posting order. */
    snprintf(path, sizeof(path), "/home/system/.notifications/%020llu-%u.txt",
             (unsigned long long)emuru_time_us(), sequence++);
    int n = snprintf(text, sizeof(text), "%s\n%s\n%s\n", title ? title : "", body ? body : "", app ? app : "");
    if (n < 0) return -1;
    if (n >= (int)sizeof(text)) n = (int)sizeof(text) - 1;
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0)
        return -1;
    long w = emuru_file_write(f, 0, text, (size_t)n);
    emuru_object_close(f.token);
    return w == n ? 0 : -1;
}

char *ui_clipboard_get(size_t *out_n) {
    emuru_file f;
    *out_n = 0;
    if (emuru_namespace_open(emuru_root_namespace(), UI_CLIPBOARD, EMURU_OPEN_READ, &f) < 0) return 0;
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap + 1);
    while (buf) {
        long r = emuru_file_read(f, n, buf + n, cap - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n < cap) break;
        char *grown = realloc(buf, cap * 2 + 1);
        if (!grown) break;
        buf = grown;
        cap *= 2;
    }
    emuru_object_close(f.token);
    if (!buf || !n) { free(buf); return 0; }
    buf[n] = 0;
    *out_n = n;
    return buf;
}

/* One caret for the one focused field: focus moves rarely, so a single slot
 * is enough and fields need no state of their own. */
static struct { uintptr_t id; size_t caret; int all; } line;

static int word_char(char c) { return c != ' ' && c != '/' && c != '.' && c != '-' && c != '_'; }

size_t ui_line_edit(ui_app *app, uintptr_t id, char *text, size_t capacity, int secret,
                    const ui_font *font, float click_x, int *all) {
    size_t length = strlen(text);
    if (line.id != id) { line.id = id; line.caret = length; line.all = 0; }
    if (line.caret > length) line.caret = length;
    if (click_x >= 0 && font) {
        /* The caret goes to the nearest character boundary. */
        size_t best = 0;
        float best_d = 1e9f;
        for (size_t i = 0; i <= length; ++i) {
            float x;
            if (secret) {
                char dots[3 * 256 + 1];
                size_t k = 0;
                for (size_t j = 0; j < i && k + 3 < sizeof(dots); ++j) { dots[k++] = (char)0xe2; dots[k++] = (char)0x80; dots[k++] = (char)0xa2; }
                dots[k] = 0;
                x = ui_text_width(font, dots);
            } else {
                x = ui_text_width_n(font, text, i);
            }
            float d = x > click_x ? x - click_x : click_x - x;
            if (d < best_d) { best_d = d; best = i; }
        }
        line.caret = best;
        line.all = 0;
    }
    int ctrl = (app->modifiers & EMURU_MOD_CTRL) != 0;
    uint32_t key = app->key_pressed;
    /* Replacing a full selection starts from an empty field. */
#define CLEAR_IF_ALL() do { if (line.all) { text[0] = 0; length = 0; line.caret = 0; line.all = 0; } } while (0)
    for (int i = 0; i < app->typed_count; ++i) {
        uint32_t c = app->typed[i];
        if (c < 32 || c >= 127) continue;
        CLEAR_IF_ALL();
        if (length + 1 >= capacity) break;
        memmove(text + line.caret + 1, text + line.caret, length - line.caret + 1);
        text[line.caret++] = (char)c;
        length++;
    }
    if (ctrl && key) {
        uint32_t letter = emuru_key_text(key, 0);
        if (letter == 'a') { line.all = length > 0; line.caret = length; }
        else if ((letter == 'c' || letter == 'x') && !secret && length) {
            ui_clipboard_put(text, length);
            if (letter == 'x') { text[0] = 0; length = 0; line.caret = 0; }
            line.all = 0;
        } else if (letter == 'v') {
            size_t n = 0;
            char *clip = ui_clipboard_get(&n);
            if (clip) {
                CLEAR_IF_ALL();
                for (size_t j = 0; j < n && length + 1 < capacity; ++j) {
                    char c = clip[j] == '\n' || clip[j] == '\t' ? ' ' : clip[j];
                    if ((unsigned char)c < 32 || (unsigned char)c >= 127) continue;
                    memmove(text + line.caret + 1, text + line.caret, length - line.caret + 1);
                    text[line.caret++] = c;
                    length++;
                }
                free(clip);
            }
        } else if (letter == 'u') { CLEAR_IF_ALL(); memmove(text, text + line.caret, length - line.caret + 1); length -= line.caret; line.caret = 0; }
        else if (letter == 'w' || key == EMURU_KEY_BACKSPACE) {
            CLEAR_IF_ALL();
            size_t from = line.caret;
            while (from && !word_char(text[from - 1])) from--;
            while (from && word_char(text[from - 1])) from--;
            memmove(text + from, text + line.caret, length - line.caret + 1);
            length -= line.caret - from;
            line.caret = from;
        } else if (key == EMURU_KEY_LEFT) {
            while (line.caret && !word_char(text[line.caret - 1])) line.caret--;
            while (line.caret && word_char(text[line.caret - 1])) line.caret--;
            line.all = 0;
        } else if (key == EMURU_KEY_RIGHT) {
            while (line.caret < length && !word_char(text[line.caret])) line.caret++;
            while (line.caret < length && word_char(text[line.caret])) line.caret++;
            line.all = 0;
        }
    } else if (key == EMURU_KEY_BACKSPACE) {
        if (line.all) CLEAR_IF_ALL();
        else if (line.caret) { memmove(text + line.caret - 1, text + line.caret, length - line.caret + 1); line.caret--; length--; }
    } else if (key == EMURU_KEY_DELETE) {
        if (line.all) CLEAR_IF_ALL();
        else if (line.caret < length) { memmove(text + line.caret, text + line.caret + 1, length - line.caret); length--; }
    } else if (key == EMURU_KEY_LEFT) { if (line.all) line.caret = 0; else if (line.caret) line.caret--; line.all = 0; }
    else if (key == EMURU_KEY_RIGHT) { if (line.caret < length) line.caret++; line.all = 0; }
    else if (key == EMURU_KEY_HOME) { line.caret = 0; line.all = 0; }
    else if (key == EMURU_KEY_END) { line.caret = length; line.all = 0; }
#undef CLEAR_IF_ALL
    if (all) *all = line.all;
    return line.caret;
}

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
    size_t caret = 0;
    if (focused) {
        caret = ui_line_edit(app, id, text, capacity, 0, 0, -1, 0);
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
        float caret_x = inner.x + ui_text_width_n(font, text, caret) + 1;
        ui_fill(g, caret_x, r.y + 7, 1, r.h - 14, UI_BLACK);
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
