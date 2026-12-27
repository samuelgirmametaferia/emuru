/* Paint — raster canvas with pencil, eraser, line, rectangle, oval and fill,
 * brush sizes, a colour palette, undo/redo, and PPM export. The ribbon flows
 * onto extra rows when the window is narrow; the canvas scales to fit.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <emuru/object.h>
#include "kit.h"

#define CW 1280
#define CH 800
#define UNDO_DEPTH 8
#define STATUS_H 28

static ui_app app;
static uint32_t *pixels;               /* 0xAARRGGBB canvas */
static uint32_t *snapshot;             /* stroke start, for shape preview */
static rl_image_info canvas_image;     /* BGRA8, CPU-mapped */
static int tool, size = 4;
static uint32_t color = 0xff000000;
static int drawing, sx, sy, lx, ly;
static char status[128];
static uint64_t status_until;
static int touched;                    /* canvas changed since the last save */
static int dirty_x0, dirty_y0, dirty_x1, dirty_y1, dirty_any;
static uint32_t *undo_stack[UNDO_DEPTH], *redo_stack[UNDO_DEPTH];
static int undo_n, redo_n;
static char saved_name[96];
enum { T_PENCIL, T_ERASER, T_LINE, T_RECT, T_ELLIPSE, T_FILL, T_COUNT };
static const char *tool_names[] = { "Pencil", "Eraser", "Line", "Rectangle", "Oval", "Fill" };
static const char tool_keys[] = "PELROF";
static const uint32_t palette[] = {
    0xff000000, 0xff7f7f7f, 0xff880015, 0xffed1c24, 0xffff7f27, 0xfffff200, 0xff22b14c, 0xff00a2e8, 0xff3f48cc, 0xffa349a4,
    0xffffffff, 0xffc3c3c3, 0xffb97a57, 0xffffaec9, 0xffffc90e, 0xffefe4b0, 0xffb5e61d, 0xff99d9ea, 0xff7092be, 0xffc8bfe7,
};

static void say(const char *s) {
    snprintf(status, sizeof(status), "%s", s);
    status_until = emuru_time_us() + 4000000;
}

static void mark(int x0, int y0, int x1, int y1) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= CW) x1 = CW - 1;
    if (y1 >= CH) y1 = CH - 1;
    if (!dirty_any) { dirty_x0 = x0; dirty_y0 = y0; dirty_x1 = x1; dirty_y1 = y1; dirty_any = 1; return; }
    if (x0 < dirty_x0) dirty_x0 = x0;
    if (y0 < dirty_y0) dirty_y0 = y0;
    if (x1 > dirty_x1) dirty_x1 = x1;
    if (y1 > dirty_y1) dirty_y1 = y1;
}
static void mark_all(void) { dirty_any = 0; mark(0, 0, CW - 1, CH - 1); }

static void plot(int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || x >= CW || y >= CH) return;
    pixels[y * CW + x] = c;
}
static void disc(int cx, int cy, int r, uint32_t c) {
    for (int y = -r; y <= r; ++y)
        for (int x = -r; x <= r; ++x)
            if (x * x + y * y <= r * r + r) plot(cx + x, cy + y, c);
}
static void line(int x0, int y0, int x1, int y1, int r, uint32_t c) {
    /* Pad the ordered bounds: padding the endpoints shrinks them when the line runs backwards. */
    mark((x0 < x1 ? x0 : x1) - r - 1, (y0 < y1 ? y0 : y1) - r - 1, (x0 > x1 ? x0 : x1) + r + 1, (y0 > y1 ? y0 : y1) + r + 1);
    int dx = abs(x1 - x0), dy = -abs(y1 - y0), sxd = x0 < x1 ? 1 : -1, syd = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        disc(x0, y0, r, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sxd; }
        if (e2 <= dx) { err += dx; y0 += syd; }
    }
}
static void rect_outline(int x0, int y0, int x1, int y1, int r, uint32_t c) {
    line(x0, y0, x1, y0, r, c); line(x1, y0, x1, y1, r, c); line(x1, y1, x0, y1, r, c); line(x0, y1, x0, y0, r, c);
}
static void ellipse(int x0, int y0, int x1, int y1, int r, uint32_t c) {
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, rx = fabsf((float)(x1 - x0)) * 0.5f, ry = fabsf((float)(y1 - y0)) * 0.5f;
    int steps = (int)(2 * 3.14159f * fmaxf(rx, ry)) + 8, px = 0, py = 0;
    for (int i = 0; i <= steps; ++i) {
        float t = i * 6.2831853f / steps;
        int x = (int)(cx + rx * cosf(t)), y = (int)(cy + ry * sinf(t));
        if (i) line(px, py, x, y, r, c); else { disc(x, y, r, c); mark(x - r, y - r, x + r, y + r); }
        px = x; py = y;
    }
}
static void flood(int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || x >= CW || y >= CH) return;
    uint32_t target = pixels[y * CW + x];
    if (target == c) return;
    size_t cap = (size_t)CW * CH / 2;
    int *stack = malloc(sizeof(int) * 2 * (cap + 16));
    if (!stack) return;
    size_t sp = 0;
    stack[sp++] = x; stack[sp++] = y;
    while (sp) {
        int py = stack[--sp], px = stack[--sp];
        while (px > 0 && pixels[py * CW + px - 1] == target) px--;
        int up = 0, down = 0;
        for (; px < CW && pixels[py * CW + px] == target; ++px) {
            pixels[py * CW + px] = c;
            if (py > 0) { int m = pixels[(py - 1) * CW + px] == target; if (m && !up && sp + 2 < cap) { stack[sp++] = px; stack[sp++] = py - 1; } up = m; }
            if (py + 1 < CH) { int m = pixels[(py + 1) * CW + px] == target; if (m && !down && sp + 2 < cap) { stack[sp++] = px; stack[sp++] = py + 1; } down = m; }
        }
    }
    free(stack);
}

static void upload(void) {
    if (!dirty_any) return;
    /* Copy only the changed band, then make it visible to the GPU. */
    for (int y = dirty_y0; y <= dirty_y1; ++y)
        memcpy((uint32_t *)canvas_image.pixels + (size_t)y * CW + dirty_x0, pixels + (size_t)y * CW + dirty_x0,
               (size_t)(dirty_x1 - dirty_x0 + 1) * 4);
    rl_upload(canvas_image.handle, (uint32_t)dirty_x0, (uint32_t)dirty_y0, (uint32_t)(dirty_x1 - dirty_x0 + 1),
              (uint32_t)(dirty_y1 - dirty_y0 + 1));
    dirty_any = 0;
}

/* ---- history -------------------------------------------------------------- */
static void drop_oldest(uint32_t **stack, int *n) {
    free(stack[0]);
    memmove(stack, stack + 1, sizeof(uint32_t *) * (size_t)(*n - 1));
    (*n)--;
}
static void snapshot_push(uint32_t **stack, int *n) {
    if (*n == UNDO_DEPTH) drop_oldest(stack, n);
    uint32_t *copy = malloc((size_t)CW * CH * 4);
    if (!copy) return;
    memcpy(copy, pixels, (size_t)CW * CH * 4);
    stack[(*n)++] = copy;
}
static void begin_stroke(void) {
    snapshot_push(undo_stack, &undo_n);
    for (int i = 0; i < redo_n; ++i) free(redo_stack[i]);
    redo_n = 0;
    touched = 1;
}
static void undo(void) {
    if (!undo_n) return;
    snapshot_push(redo_stack, &redo_n);
    uint32_t *prev = undo_stack[--undo_n];
    memcpy(pixels, prev, (size_t)CW * CH * 4);
    free(prev);
    mark_all();
    touched = 1;
    say("Undo");
}
static void redo(void) {
    if (!redo_n) return;
    snapshot_push(undo_stack, &undo_n);
    uint32_t *next = redo_stack[--redo_n];
    memcpy(pixels, next, (size_t)CW * CH * 4);
    free(next);
    mark_all();
    touched = 1;
    say("Redo");
}
static void clear_canvas(void) {
    begin_stroke();
    for (int i = 0; i < CW * CH; ++i) pixels[i] = 0xffffffff;
    mark_all();
    saved_name[0] = 0;
    say("New canvas");
}

/* ---- export -------------------------------------------------------------- */
static int save_ppm(const char *path) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) return -1;
    char header[32];
    int n = snprintf(header, sizeof(header), "P6\n%d %d\n255\n", CW, CH);
    emuru_file_write(f, 0, header, (size_t)n);
    unsigned char *row = malloc((size_t)CW * 3 * 16);
    if (!row) { emuru_object_close(f.token); return -1; }
    int ok = 0;
    for (int y = 0; y < CH; y += 16) {
        for (int r = 0; r < 16; ++r)
            for (int x = 0; x < CW; ++x) {
                uint32_t p = pixels[(y + r) * CW + x];
                unsigned char *o = row + (r * CW + x) * 3;
                o[0] = (p >> 16) & 255; o[1] = (p >> 8) & 255; o[2] = p & 255;
            }
        if (emuru_file_write(f, (uint64_t)n + (uint64_t)y * CW * 3, row, (size_t)CW * 3 * 16) != (long)CW * 3 * 16) ok = -1;
    }
    free(row);
    emuru_object_close(f.token);
    return ok;
}

/* Reads a binary PPM (P6, maxval 255) into the canvas, clipped to its size.
 * Paint saves this format, and Files opens .ppm here (paint.app opens=ppm). */
static int load_ppm(const char *path) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return -1;
    unsigned char head[64];
    long got = emuru_file_read(f, 0, head, sizeof(head));
    int field[3] = { 0, 0, 0 }, k = 0;
    long i = 2;
    if (got < 8 || head[0] != 'P' || head[1] != '6') { emuru_object_close(f.token); return -1; }
    while (k < 3 && i < got) {
        if (head[i] == '#') { while (i < got && head[i] != '\n') i++; continue; }
        if (head[i] >= '0' && head[i] <= '9') {
            while (i < got && head[i] >= '0' && head[i] <= '9') field[k] = field[k] * 10 + (head[i++] - '0');
            k++;
        } else i++;
    }
    i++;                                    /* one whitespace byte ends the header */
    int w = field[0], h = field[1];
    if (k < 3 || field[2] != 255 || w <= 0 || h <= 0 || w > 16384 || h > 16384) { emuru_object_close(f.token); return -1; }
    unsigned char *row = malloc((size_t)w * 3);
    if (!row) { emuru_object_close(f.token); return -1; }
    begin_stroke();
    for (int p = 0; p < CW * CH; ++p) pixels[p] = 0xffffffff;
    for (int y = 0; y < h && y < CH; ++y) {
        if (emuru_file_read(f, (uint64_t)i + (uint64_t)y * w * 3, row, (size_t)w * 3) != (long)w * 3) break;
        for (int x = 0; x < w && x < CW; ++x)
            pixels[y * CW + x] = 0xff000000u | (uint32_t)row[x * 3] << 16 | (uint32_t)row[x * 3 + 1] << 8 | row[x * 3 + 2];
    }
    free(row);
    emuru_object_close(f.token);
    mark_all();
    const char *slash = strrchr(path, '/');
    emuru_strlcpy(saved_name, slash ? slash + 1 : path, sizeof(saved_name));
    touched = 0;
    return 0;
}

static void save_image(void) {
    char pictures[160], path[200];
    ui_home_path(pictures, sizeof(pictures), "Pictures");
    emuru_namespace_create_directory(emuru_root_namespace(), pictures);
    for (int n = 1; n < 1000; ++n) {            /* first free name: never overwrite an earlier drawing */
        snprintf(path, sizeof(path), "%s/paint-%d.ppm", pictures, n);
        emuru_entry e;
        if (emuru_namespace_describe(emuru_root_namespace(), path, &e) != EMURU_OK) break;
    }
    char msg[160];
    if (save_ppm(path)) { say("Save failed"); return; }
    snprintf(msg, sizeof(msg), "Saved %s", path);
    say(msg);
    const char *slash = strrchr(path, '/');
    emuru_strlcpy(saved_name, slash + 1, sizeof(saved_name));
    touched = 0;
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    if (e->modifiers & EMURU_MOD_CTRL) {
        if (e->code == 31) save_image();                                       /* S */
        else if (e->code == 49) clear_canvas();                                /* N */
        else if (e->code == 44) { if (e->modifiers & EMURU_MOD_SHIFT) redo(); else undo(); }   /* Z */
        else if (e->code == 21) redo();                                        /* Y */
        return;
    }
    if (e->text == '[' && size > 2) size /= 2;
    else if (e->text == ']' && size < 16) size *= 2;
    else if (e->text) {
        for (int i = 0; i < T_COUNT; ++i)
            if (e->text == (uint32_t)tool_keys[i] || e->text == (uint32_t)tool_keys[i] + 32) tool = i;
    }
}

/* ---- drawing -------------------------------------------------------------- */
static void tool_glyph(ui_gfx *g, int t, ui_rect r, uint32_t fg, uint32_t bg) {
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    switch (t) {
    case T_PENCIL: ui_icon(g, K.icons_big, ICON_BRUSH, r, fg); break;
    case T_FILL: ui_icon(g, K.icons_big, ICON_PALETTE, r, fg); break;
    case T_ERASER:
        ui_round(g, cx - 10, cy - 6, 20, 13, 2, fg);
        ui_fill(g, cx - 8, cy - 4, 8, 9, bg);
        break;
    case T_LINE: ui_line(g, cx - 9, cy + 9, cx + 9, cy - 9, 2, fg); break;
    case T_RECT: ui_border(g, cx - 10, cy - 7, 20, 14, 2, fg); break;
    case T_ELLIPSE:
        ui_circle(g, cx, cy, 10, fg);
        ui_circle(g, cx, cy, 8, bg);
        break;
    }
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    uint64_t now = emuru_time_us();
    if (status[0] && now > status_until) status[0] = 0;
    ui_fill(g, 0, 0, w, h, kit_mix(K.surface, K.bg, 0.4f));

    /* ---- ribbon: groups flow onto extra rows ---- */
    const float BTN = 40, GAP = 4, GROUP_GAP = 24, ROWH = 76;
    float gw[4] = { T_COUNT * (BTN + GAP) - GAP, 4 * (BTN + GAP) - GAP, BTN + 8 + 10 * 22 - 2, 4 * (BTN + GAP) - GAP };
    float gx[4], gy[4];
    float x = KIT_PAD, y = 8;
    int rows = 1;
    for (int i = 0; i < 4; ++i) {
        if (x > KIT_PAD && x + gw[i] > w - KIT_PAD) { x = KIT_PAD; y += ROWH; rows++; }
        gx[i] = x; gy[i] = y;
        x += gw[i] + GROUP_GAP;
    }
    float ribbon = 8 + rows * ROWH;
    ui_fill(g, 0, 0, w, ribbon, K.panel);
    ui_fill(g, 0, ribbon, w, 1, K.border);

    /* Tools */
    int hover_tool = -1;
    for (int t = 0; t < T_COUNT; ++t) {
        ui_rect r = { gx[0] + t * (BTN + GAP), gy[0] + 24, BTN, BTN };
        int over = ui_inside(a, r);
        if (over) hover_tool = t;
        uint32_t bg = tool == t ? K.sel : over ? K.hover : K.panel;
        kit_box(g, r, bg);
        if (tool == t) ui_border(g, r.x, r.y, r.w, r.h, 1, K.accent);
        tool_glyph(g, t, r, K.text, bg);
        if (over && a->mouse_pressed) tool = t;
    }
    char label[48];
    snprintf(label, sizeof(label), "%s (%c)", tool_names[hover_tool >= 0 ? hover_tool : tool], tool_keys[hover_tool >= 0 ? hover_tool : tool]);
    ui_text(g, K.small, gx[0], gy[0] + 2, K.dim, label);
    /* Brush size */
    snprintf(label, sizeof(label), "Size %d px", size);
    ui_text(g, K.small, gx[1], gy[1] + 2, K.dim, label);
    for (int i = 0; i < 4; ++i) {
        int sz = 2 << i;
        ui_rect r = { gx[1] + i * (BTN + GAP), gy[1] + 24, BTN, BTN };
        int over = ui_inside(a, r);
        kit_box(g, r, size == sz ? K.sel : over ? K.hover : K.panel);
        if (size == sz) ui_border(g, r.x, r.y, r.w, r.h, 1, K.accent);
        ui_circle(g, r.x + BTN * 0.5f, r.y + BTN * 0.5f, 1.5f + sz * 0.9f, K.text);
        if (over && a->mouse_pressed) size = sz;
    }
    /* Colours */
    ui_text(g, K.small, gx[2], gy[2] + 2, K.dim, "Colour");
    ui_rect cur = { gx[2], gy[2] + 24, BTN, BTN };
    ui_fill(g, cur.x, cur.y, cur.w, cur.h, color);
    ui_border(g, cur.x, cur.y, cur.w, cur.h, 2, K.border);
    for (int i = 0; i < 20; ++i) {
        ui_rect r = { gx[2] + BTN + 8 + (i % 10) * 22.0f, gy[2] + 24 + (i / 10) * 22.0f, 20, 20 };
        int over = ui_inside(a, r);
        ui_fill(g, r.x, r.y, r.w, r.h, palette[i]);
        ui_border(g, r.x, r.y, r.w, r.h, color == palette[i] ? 2 : 1, color == palette[i] ? K.accent : (over ? K.text : K.border));
        if (over && a->mouse_pressed) color = palette[i];
    }
    /* Edit actions */
    ui_text(g, K.small, gx[3], gy[3] + 2, K.dim, "Edit");
    struct { uint32_t icon; int enabled; int id; } acts[4] = {
        { ICON_BACK, undo_n > 0, 0 }, { ICON_FORWARD, redo_n > 0, 1 }, { ICON_ADD, 1, 2 }, { ICON_SAVE, 1, 3 } };
    for (int i = 0; i < 4; ++i) {
        ui_rect r = { gx[3] + i * (BTN + GAP), gy[3] + 24, BTN, BTN };
        if (kit_button_ex(a, g, 200 + i, r, 0, acts[i].icon, KIT_FLAT, acts[i].enabled, 0)) {
            if (i == 0) undo(); else if (i == 1) redo(); else if (i == 2) clear_canvas(); else save_image();
        }
    }
    if (w > gx[3] + gw[3] + 220 && rows == 1) {
        ui_text_box(g, K.small, (ui_rect){ w - 232, gy[3] + 24, 216, BTN }, 2, K.faint, "Ctrl+Z undo \xc2\xb7 Ctrl+S save");
    }

    /* ---- canvas ---- */
    float vx = KIT_PAD, vy = ribbon + KIT_PAD;
    float vw = w - 2 * KIT_PAD, vh = h - ribbon - STATUS_H - 2 * KIT_PAD;
    if (vw < 16) vw = 16;
    if (vh < 16) vh = 16;
    float scale = fminf(vw / CW, vh / CH);
    if (scale > 1) scale = 1;
    float cw = CW * scale, ch = CH * scale;
    float cx = floorf(vx + (vw - cw) * 0.5f), cy = floorf(vy + (vh - ch) * 0.5f);
    ui_shadow(g, cx, cy, cw, ch, 0, 10, 0x50000000);
    int px = (int)floorf((a->mouse_x - cx) / scale), py = (int)floorf((a->mouse_y - cy) / scale);
    int inside = a->mouse_x >= cx && a->mouse_x < cx + cw && a->mouse_y >= cy && a->mouse_y < cy + ch;
    uint32_t paint_color = tool == T_ERASER ? 0xffffffff : color;
    int r_brush = tool == T_ERASER ? size : size / 2;
    if (a->mouse_pressed && inside) {
        if (tool == T_FILL) { begin_stroke(); flood(px, py, color); mark_all(); }
        else {
            begin_stroke();
            drawing = 1; sx = lx = px; sy = ly = py;
            memcpy(snapshot, pixels, (size_t)CW * CH * 4);
            if (tool == T_PENCIL || tool == T_ERASER) { disc(px, py, r_brush, paint_color); mark(px - r_brush, py - r_brush, px + r_brush, py + r_brush); }
        }
    }
    if (drawing && !a->mouse_down) drawing = 0;
    if (drawing) {
        if (tool == T_PENCIL || tool == T_ERASER) {
            if (px != lx || py != ly) line(lx, ly, px, py, r_brush, paint_color);
        } else if (px != lx || py != ly || a->mouse_pressed) {
            /* Restore the stroke start inside the previous shape's bounds only. */
            int bx0 = sx < lx ? sx : lx, bx1 = sx < lx ? lx : sx, by0 = sy < ly ? sy : ly, by1 = sy < ly ? ly : sy;
            int pad = size + 2;
            bx0 = bx0 - pad < 0 ? 0 : bx0 - pad; by0 = by0 - pad < 0 ? 0 : by0 - pad;
            bx1 = bx1 + pad >= CW ? CW - 1 : bx1 + pad; by1 = by1 + pad >= CH ? CH - 1 : by1 + pad;
            for (int yy = by0; yy <= by1; ++yy)
                memcpy(pixels + (size_t)yy * CW + bx0, snapshot + (size_t)yy * CW + bx0, (size_t)(bx1 - bx0 + 1) * 4);
            mark(bx0, by0, bx1, by1);
            if (tool == T_LINE) line(sx, sy, px, py, size / 2, color);
            else if (tool == T_RECT) rect_outline(sx, sy, px, py, size / 2, color);
            else if (tool == T_ELLIPSE) ellipse(sx, sy, px, py, size / 2, color);
        }
        lx = px; ly = py;
    }
    upload();
    ui_clip_push(g, vx - 2, vy - 2, vw + 4, vh + 4);
    ui_image(g, canvas_image.handle, (float)CW, (float)CH, (ui_rect){ 0, 0, CW, CH }, (ui_rect){ cx, cy, cw, ch }, 0xffffffff);
    /* Brush outline follows the pointer for the freehand tools. */
    if (inside && !drawing && (tool == T_PENCIL || tool == T_ERASER)) {
        float rr = (r_brush + 0.5f) * scale;
        if (rr < 2) rr = 2;
        for (int k = 0; k < 32; ++k) {
            float t0 = k * 6.2831853f / 32, t1 = (k + 1) * 6.2831853f / 32;
            float mx = (float)a->mouse_x, my = (float)a->mouse_y;
            ui_line(g, mx + cosf(t0) * (rr + 1), my + sinf(t0) * (rr + 1), mx + cosf(t1) * (rr + 1), my + sinf(t1) * (rr + 1), 1.5f, 0xff000000);
            ui_line(g, mx + cosf(t0) * rr, my + sinf(t0) * rr, mx + cosf(t1) * rr, my + sinf(t1) * rr, 1.0f, 0xffffffff);
        }
    }
    ui_clip_pop(g);
    /* ---- status bar ---- */
    ui_fill(g, 0, h - STATUS_H, w, STATUS_H, K.panel);
    ui_fill(g, 0, h - STATUS_H, w, 1, K.border);
    char s[200];
    if (inside) snprintf(s, sizeof(s), "%d, %d px", px, py); else snprintf(s, sizeof(s), "%dx%d px", CW, CH);
    ui_text_box(g, K.small, (ui_rect){ KIT_PAD, h - STATUS_H, 160, STATUS_H }, 0, K.dim, s);
    snprintf(s, sizeof(s), "%d%%", (int)(scale * 100 + 0.5f));
    ui_text_box(g, K.small, (ui_rect){ w - KIT_PAD - 56, h - STATUS_H, 56, STATUS_H }, 2, K.dim, s);
    if (status[0]) kit_label(g, K.small, (ui_rect){ 176, h - STATUS_H, w - 176 - 88, STATUS_H }, 0, K.text, status);
    {
        char title[128];
        snprintf(title, sizeof(title), "%s%s - Paint", touched ? "*" : "", saved_name[0] ? saved_name : "Untitled");
        static char last[128];
        if (strcmp(title, last)) { emuru_strlcpy(last, title, sizeof(last)); emuru_window_set_title(a->window, title); }
    }
    a->redraw_interval_us = status[0] ? 1000000 : 0;
}

int main(int argc, char **argv) {
    if (ui_app_init(&app, "Untitled - Paint", 1100, 720, 320, 360, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    pixels = malloc((size_t)CW * CH * 4);
    snapshot = malloc((size_t)CW * CH * 4);
    if (!pixels || !snapshot) return 1;
    for (int i = 0; i < CW * CH; ++i) pixels[i] = 0xffffffff;
    if (rl_image_create(CW, CH, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &canvas_image)) return 1;
    mark_all();
    if (argc > 1 && argv[1][0] == '/') {
        char msg[160];
        snprintf(msg, sizeof(msg), load_ppm(argv[1]) ? "Could not open %s" : "Opened %s", argv[1]);
        say(msg);
    }
    upload();
    {
        char pictures[160];
        ui_home_path(pictures, sizeof(pictures), "Pictures");
        emuru_namespace_create_directory(emuru_root_namespace(), pictures);
    }
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
