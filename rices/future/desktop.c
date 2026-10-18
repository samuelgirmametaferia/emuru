/* Future: night glass over a live aurora. The rice Emuru boots into.
 *
 * Boot: a cinematic title plays once per session. "This is Emuru" rises out of
 * black with "Emuru" in white and a band of light sweeps across it; "Emuru"
 * then blooms into violet; the line gives way to the wordmark "emuru" over
 * "the future.", and the night scene fades in beneath. Any key or click skips.
 *
 * Desktop: the GPU's live aurora (user/ui/aurora.c) behind a baked mountain
 * lake (bake.py), dark glass windows, a quiet clock top-right, a faint
 * wordmark top-left (the main menu) and a glass dock with monochrome glyphs.
 *
 * Design system (every value below is one of these tokens):
 *   surfaces  glass #0b0f16 at 86-94% opacity, hairline white at 8-14%
 *   text      ink #e9edf2, ink-2 #a3acb9, ink-3 #6f7a88 (>= 4.5:1 on glass)
 *   accent    Emuru violet #9d7bff, the only colour the interface adds
 *   type      Instrument Sans 13/15/24, Open Sans Light 64 for the clock,
 *             Instrument Serif 96 for the boot line; the day name is 11 px
 *             uppercase on a 4 px letter spacing
 *   shape     radius 12 windows, 18 dock, 6 controls; spacing on an 8 px grid
 *
 * Keys: Super = launcher, Super+Enter = terminal, Super+Up/Down = maximize /
 *       restore-or-minimize, Super+L = lock, Alt+Tab = cycle, Alt+F4 = close.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include <ui.h>
#include <desk.h>
#include <emuru/window.h>

#define MAX_WINDOWS 48
#define MENU_H 0                 /* no menu bar: the scene runs to the top edge */
#define TITLE_H 34
#define BORDER 1
#define RESIZE_GRIP 6
#define CAPTION_W 36
#define DOCK_ITEM 44
#define DOCK_GAP 10
#define DOCK_PAD 10
#define DOCK_RESERVE 84          /* bottom band kept clear for the dock */
#define RADIUS 12

enum { CURSOR_ARROW, CURSOR_IBEAM, CURSOR_WE, CURSOR_NS, CURSOR_NWSE, CURSOR_NESW, CURSOR_HAND, CURSOR_BUSY };
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_MIN, HIT_MAX, HIT_CLOSE,
       HIT_N, HIT_S, HIT_E, HIT_W, HIT_NE, HIT_NW, HIT_SE, HIT_SW };

/* Palette (literal; the desktop does not go through the theme remap). */
#define C_INK     0xffe9edf2u      /* primary text: 15:1 on glass */
#define C_INK2    0xffa3acb9u      /* secondary text: 7.9:1 on glass */
#define C_INK3    0xff6f7a88u      /* tertiary text: 4.6:1 on glass */
#define C_GLASS   0xdc0b0f16u      /* window and panel glass */
#define C_GLASS_HI 0xf00e131cu     /* focused title strip, launcher */
#define C_ACCENT  0xff9d7bffu      /* Emuru violet */
#define C_ACCENT_SOFT 0x2e9d7bffu
#define C_DANGER  0xffff6b6bu

static uint32_t fade(uint32_t c, uint32_t a8) {
    uint32_t a = ((c >> 24) * a8 + 127) / 255;
    return (c & 0x00ffffffu) | (a << 24);
}

/* Apps declare themselves in /system/apps/<name>.app (desk.h). */
static desk_app apps[DESK_MAX_APPS];
static int app_count;
#define APP_COUNT app_count
static const char *pinned_commands[] = { "files", "terminal", "edit", "harvard", "studio", "tasks", "settings" };
#define PINNED_COUNT (int)(sizeof(pinned_commands) / sizeof(pinned_commands[0]))
static int pinned[PINNED_COUNT];
static int app_by_command(const char *command) {
    for (int i = 0; i < app_count; ++i) if (!strcmp(apps[i].command, command)) return i;
    return -1;
}

typedef struct {
    int used;
    emuru_window id;
    uint64_t owner;
    int x, y, w, h;        /* client rectangle in screen space */
    int restore_x, restore_y, restore_w, restore_h;
    int maximized, minimized;
    uint32_t image, image_w, image_h, content_w, content_h, flags, min_w, min_h;
    uint64_t serial;
    char title[64];
    int app;               /* index into apps, -1 unknown */
    uint64_t opened_us;
} managed;

static struct {
    rl_image display;
    uint32_t width, height;
    ui_gfx g;
    rl_image_info wallpaper, cursors;
    uint8_t hot[8][2];
    managed windows[MAX_WINDOWS];
    int order[MAX_WINDOWS];   /* z order, bottom first */
    int count, focused;
    int mouse_x, mouse_y, buttons;
    uint32_t modifiers;
    int drag_kind, drag_window, drag_x, drag_y, drag_wx, drag_wy, drag_ww, drag_wh;
    int capture, press_hit, press_window;
    uint64_t last_click_us;
    int last_click_target;
    /* launcher */
    int launcher_open, launcher_sel;
    float launcher_anim;
    char query[64];
    /* dock */
    float dock_focus;         /* smoothed pointer x for magnification, <0 none */
    int dock_hover;
    /* toast */
    uint64_t toast_from, toast_until;
    char toast_title[64], toast_body[128];
    int dirty, backend, meta_down, meta_used;
    emuru_system_info sys;
    uint64_t launched[64];
    int launched_pid_count;
    desk_settings settings;
    desk_menu menu;
    desk_lock lock;
    rl_image_info own_wallpaper;
    char wallpaper_path[128];
    int cursor_dark, menu_window;
    int capture_pending;      /* render the next frame into a screenshot */
    ui_rect clock_hit, mark_hit;  /* clock opens Calendar, wordmark the main menu */
    rl_image_info range;      /* mountains and lake, alpha over the live sky */
    int intro;                /* boot title playing */
    uint64_t intro_start;
} d;

#define FUTURE_WIDGETS DESK_W_CLOCK
static const desk_rice_info future_info = { "future", "Aurora over the lake (live)", DESK_W_CLOCK, 0 };

static ui_font *f_ui, *f_bold, *f_small, *f_title, *f_search;
static ui_font *i20, *i24, *i28;
static ui_font *f_clock, *f_day, *f_mark, *f_serif, *f_word, *f_tag;

/* ---- helpers ------------------------------------------------------------- */
static int load_image(const char *path, rl_image_info *out, uint8_t hot[8][2]) {
    return ui_image_read(path, out, hot, hot ? 16 : 0, 8192);
}

static void toast(const char *title, const char *body) {
    emuru_strlcpy(d.toast_title, title, sizeof(d.toast_title));
    emuru_strlcpy(d.toast_body, body, sizeof(d.toast_body));
    d.toast_from = emuru_time_us();
    d.toast_until = d.toast_from + 4500000;
    d.dirty = 1;
}

static void launch(int app) {
    if (app < 0 || app >= app_count) return;
    emuru_process process;
    long r = desk_launch(&apps[app], "", &process);
    emuru_log("future: launch %s -> %ld", apps[app].exec, r);
    if (r < 0) {
        char body[128];
        snprintf(body, sizeof(body), "%s could not start: %s.", apps[app].name,
                 r == EMURU_EPERM ? "not permitted" : "out of processes or memory");
        toast("App unavailable", body);
        return;
    }
    if (d.launched_pid_count < 64) d.launched[d.launched_pid_count++] = process.pid;
    emuru_object_close(process.output.token);
    if (process.control) emuru_object_close(process.control);
}

static void reap_children(void) {
    static emuru_process_info list[64];
    int n = emuru_system_processes(list, 64);
    if (n < 0) return;
    for (int i = 0; i < d.launched_pid_count; ++i) {
        int alive = 0;
        for (int j = 0; j < n; ++j) if (list[j].pid == d.launched[i]) alive = 1;
        if (!alive) {
            emuru_process_wait(d.launched[i]);
            emuru_process_reap(d.launched[i]);
            d.launched[i--] = d.launched[--d.launched_pid_count];
        }
    }
}

static int app_for_title(const char *title) {
    for (int i = 0; i < APP_COUNT; ++i)
        if (strstr(title, apps[i].name)) return i;
    if (strstr(title, "Explorer")) return 3;
    return -1;
}

/* ---- window bookkeeping --------------------------------------------------- */
static int work_top(void) { return MENU_H; }
static int work_bottom(void) { return (int)d.height - DOCK_RESERVE; }

static int find_window(emuru_window id) {
    for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used && d.windows[i].id == id) return i;
    return -1;
}

static void raise_window(int index) {
    int pos = -1;
    for (int i = 0; i < d.count; ++i) if (d.order[i] == index) pos = i;
    if (pos < 0) return;
    for (int i = pos; i < d.count - 1; ++i) d.order[i] = d.order[i + 1];
    d.order[d.count - 1] = index;
}

static void focus(int index) {
    if (d.focused == index) return;
    emuru_event e;
    memset(&e, 0, sizeof(e));
    e.kind = EMURU_EVENT_FOCUS;
    if (d.focused >= 0 && d.windows[d.focused].used) {
        e.value = 0;
        emuru_compositor_post(d.windows[d.focused].id, &e);
    }
    d.focused = index;
    if (index >= 0) {
        raise_window(index);
        e.value = 1;
        emuru_compositor_post(d.windows[index].id, &e);
    }
    d.dirty = 1;
}

static void focus_top(int except) {
    d.focused = -1;
    for (int k = d.count - 1; k >= 0; --k) {
        int i = d.order[k];
        if (i != except && !d.windows[i].minimized) { focus(i); return; }
    }
}

static void configure(managed *w) {
    emuru_compositor_configure(w->id, (uint32_t)w->w, (uint32_t)w->h, 0);
}

static int decorated(const managed *w) { return !(w->flags & EMURU_WINDOW_UNDECORATED); }

static void sync_windows(void) {
    static emuru_window_info infos[MAX_WINDOWS];
    int n = emuru_compositor_list(infos, MAX_WINDOWS);
    if (n < 0) return;
    for (int i = 0; i < MAX_WINDOWS; ++i) {
        if (!d.windows[i].used) continue;
        int alive = 0;
        for (int j = 0; j < n; ++j) if (infos[j].window == d.windows[i].id) alive = 1;
        if (!alive) {
            d.windows[i].used = 0;
            int pos = -1;
            for (int k = 0; k < d.count; ++k) if (d.order[k] == i) pos = k;
            if (pos >= 0) { for (int k = pos; k < d.count - 1; ++k) d.order[k] = d.order[k + 1]; d.count--; }
            if (d.focused == i) focus_top(i);
            if (d.capture == i) d.capture = -1;
            d.dirty = 1;
        }
    }
    for (int j = 0; j < n; ++j) {
        int index = find_window(infos[j].window);
        if (index < 0) {
            for (int i = 0; i < MAX_WINDOWS; ++i) if (!d.windows[i].used) { index = i; break; }
            if (index < 0) continue;
            managed *w = &d.windows[index];
            memset(w, 0, sizeof(*w));
            w->used = 1;
            w->id = infos[j].window;
            w->owner = infos[j].owner;
            w->w = (int)infos[j].width;
            w->h = (int)infos[j].height;
            int avail_h = work_bottom() - work_top() - TITLE_H - 24;
            if (w->w > (int)d.width - 48) w->w = (int)d.width - 48;
            if (w->h > avail_h) w->h = avail_h;
            /* Cascade new windows around the optical centre of the work area. */
            int cascade = (d.count % 6) * 32;
            w->x = ((int)d.width - w->w) / 2 - 80 + cascade;
            w->y = work_top() + (work_bottom() - work_top() - w->h - TITLE_H) / 2 + TITLE_H - 24 + cascade;
            if (w->x < 16) w->x = 16;
            if (w->y < work_top() + TITLE_H + 12) w->y = work_top() + TITLE_H + 12;
            w->opened_us = emuru_time_us();
            d.order[d.count++] = index;
            if (w->w != (int)infos[j].width || w->h != (int)infos[j].height) configure(w);
            focus(index);
        }
        managed *w = &d.windows[index];
        if (w->serial != infos[j].serial) d.dirty = 1;
        w->serial = infos[j].serial;
        w->image = infos[j].image;
        w->image_w = infos[j].image_width;
        w->image_h = infos[j].image_height;
        w->content_w = infos[j].content_width;
        w->content_h = infos[j].content_height;
        w->flags = infos[j].flags;
        w->min_w = infos[j].min_width;
        w->min_h = infos[j].min_height;
        memcpy(w->title, infos[j].title, sizeof(w->title));
        w->title[63] = 0;
        if (w->app <= 0) w->app = app_for_title(w->title);
    }
}

static void frame_rect(const managed *w, int *x, int *y, int *fw, int *fh) {
    int title = decorated(w) ? TITLE_H : 0;
    int border = decorated(w) && !w->maximized ? BORDER : 0;
    *x = w->x - border;
    *y = w->y - title - border;
    *fw = w->w + border * 2;
    *fh = w->h + title + border * 2;
}

static void maximize(managed *w, int on) {
    if (on == w->maximized) return;
    if (on) {
        w->restore_x = w->x; w->restore_y = w->y; w->restore_w = w->w; w->restore_h = w->h;
        w->x = 0; w->y = work_top() + TITLE_H; w->w = (int)d.width; w->h = work_bottom() - work_top() - TITLE_H;
    } else {
        w->x = w->restore_x; w->y = w->restore_y; w->w = w->restore_w; w->h = w->restore_h;
    }
    w->maximized = on;
    w->opened_us = emuru_time_us();
    configure(w);
    d.dirty = 1;
}

static void close_window(managed *w) {
    emuru_event e;
    memset(&e, 0, sizeof(e));
    e.kind = EMURU_EVENT_CLOSE;
    emuru_compositor_post(w->id, &e);
}

static void minimize(int index) {
    d.windows[index].minimized = 1;
    if (d.focused == index) focus_top(index);
    d.dirty = 1;
}

/* Caption buttons sit on the right: minimize, maximize, close. */
/* Hit target for a caption control: 0 close, 1 maximize, 2 minimize, laid
 * out right to left on a 28 px pitch with a 12 px inset. */
static ui_rect caption_rect(const managed *w, int which) {
    int fx, fy, fw, fh;
    frame_rect(w, &fx, &fy, &fw, &fh);
    float right = (float)(fx + fw) - 12;
    return (ui_rect){ right - 28 * (which + 1) + 2, (float)fy + (TITLE_H - 28) * 0.5f, 28, 28 };
}

static int hit_window(const managed *w, int x, int y) {
    int fx, fy, fw, fh;
    frame_rect(w, &fx, &fy, &fw, &fh);
    int grip = (w->flags & EMURU_WINDOW_RESIZABLE) && !w->maximized ? RESIZE_GRIP : 0;
    if (x < fx - grip || x >= fx + fw + grip || y < fy - grip || y >= fy + fh + grip) return HIT_NONE;
    if (grip) {
        int left = x < fx + 2, right = x >= fx + fw - 2, top = y < fy + 2, bottom = y >= fy + fh - 2;
        if (x < fx) left = 1;
        if (x >= fx + fw) right = 1;
        if (y < fy) top = 1;
        if (y >= fy + fh) bottom = 1;
        if (top && left) return HIT_NW;
        if (top && right) return HIT_NE;
        if (bottom && left) return HIT_SW;
        if (bottom && right) return HIT_SE;
        if (left) return HIT_W;
        if (right) return HIT_E;
        if (top) return HIT_N;
        if (bottom) return HIT_S;
    }
    if (decorated(w) && y < w->y) {
        for (int k = 0; k < 3; ++k) {
            ui_rect r = caption_rect(w, k);
            if (x >= r.x && x < r.x + r.w + 4 && y >= r.y && y < r.y + r.h) {
                if (k == 0) return HIT_CLOSE;
                if (k == 1) return (w->flags & EMURU_WINDOW_RESIZABLE) ? HIT_MAX : HIT_TITLE;
                return HIT_MIN;
            }
        }
        return HIT_TITLE;
    }
    if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) return HIT_CLIENT;
    return HIT_TITLE;
}

static int window_at(int x, int y, int *hit) {
    for (int k = d.count - 1; k >= 0; --k) {
        managed *w = &d.windows[d.order[k]];
        if (w->minimized) continue;
        int h = hit_window(w, x, y);
        if (h != HIT_NONE) { *hit = h; return d.order[k]; }
    }
    *hit = HIT_NONE;
    return -1;
}

/* ---- dock ------------------------------------------------------------------ */
typedef struct { int app, window, launcher; float x, size; } dock_item;

static int window_for_app(int app) {
    for (int k = d.count - 1; k >= 0; --k)
        if (d.windows[d.order[k]].app == app) return d.order[k];
    return -1;
}

/* Lays the dock out for the current pointer: items near the pointer grow
 * (gaussian falloff), the strip stays centred. Returns the item count. */
static int dock_layout(dock_item *out, int max, float *strip_x, float *strip_w, int *separator) {
    int n = 0;
    out[n++] = (dock_item){ -1, -1, 1, 0, 0 };
    for (int p = 0; p < PINNED_COUNT && n < max; ++p)
        if (pinned[p] >= 0) out[n++] = (dock_item){ pinned[p], window_for_app(pinned[p]), 0, 0, 0 };
    *separator = n;
    for (int k = 0; k < d.count && n < max; ++k) {
        managed *w = &d.windows[d.order[k]];
        int is_pinned = 0, seen = 0;
        for (int p = 0; p < PINNED_COUNT; ++p) if (w->app == pinned[p]) is_pinned = 1;
        for (int j = *separator; j < n; ++j) if (out[j].app == w->app && w->app >= 0) seen = 1;
        if (is_pinned || seen) continue;
        out[n++] = (dock_item){ w->app, d.order[k], 0, 0, 0 };
    }
    float base_w = n * DOCK_ITEM + (n - 1) * DOCK_GAP + (n > *separator ? 2 * DOCK_GAP + 1 : 0);
    float x = floorf(((float)d.width - base_w) * 0.5f);
    float total = 0;
    for (int i = 0; i < n; ++i) {
        float centre = x + i * (DOCK_ITEM + DOCK_GAP) + (i >= *separator && n > *separator ? 2 * DOCK_GAP + 1 : 0) + DOCK_ITEM * 0.5f;
        float k = 0;
        if (d.dock_focus >= 0) { float dx = (centre - d.dock_focus) / 78.0f; k = expf(-dx * dx); }
        out[i].size = DOCK_ITEM * (1.0f + 0.38f * k);
        total += out[i].size;
    }
    total += (n - 1) * DOCK_GAP + (n > *separator ? 2 * DOCK_GAP + 1 : 0);
    float cx = floorf(((float)d.width - total) * 0.5f);
    *strip_x = cx - DOCK_PAD;
    *strip_w = total + DOCK_PAD * 2;
    for (int i = 0; i < n; ++i) {
        if (i == *separator && n > *separator) cx += 2 * DOCK_GAP + 1 - DOCK_GAP;
        out[i].x = cx;
        cx += out[i].size + DOCK_GAP;
    }
    return n;
}

static float dock_top(void) { return (float)d.height - DOCK_ITEM - DOCK_PAD * 2 - 14; }

static int in_dock_zone(void) {
    return d.mouse_y >= dock_top() - 30 && !d.launcher_open && !d.drag_kind;
}

/* ---- launcher ---------------------------------------------------------------- */
static int launcher_results(int *out) {
    int m = 0;
    for (int i = 0; i < APP_COUNT; ++i)
        if (!d.query[0] || emuru_strcasestr(apps[i].name, d.query)) out[m++] = i;
    return m;
}

#define LAUNCHER_W 680
#define GRID_COLS 5
#define GRID_CELL_W 120
#define GRID_CELL_H 108
#define LIST_ROW 48
static ui_rect launcher_rect(int m) {
    float h;
    if (!d.query[0]) h = 64 + 16 + ((m + GRID_COLS - 1) / GRID_COLS) * GRID_CELL_H + 16;
    else h = 64 + 8 + (m ? (m > 7 ? 7 : m) * LIST_ROW : 56) + 8;
    return (ui_rect){ floorf(((float)d.width - LAUNCHER_W) * 0.5f), floorf((float)d.height * 0.15f), LAUNCHER_W, h };
}

static ui_rect launcher_item(int i, int m) {
    ui_rect p = launcher_rect(m);
    if (!d.query[0]) {
        float gx = p.x + (p.w - GRID_COLS * GRID_CELL_W) * 0.5f;
        return (ui_rect){ gx + (i % GRID_COLS) * GRID_CELL_W, p.y + 64 + 16 + (i / GRID_COLS) * GRID_CELL_H, GRID_CELL_W, GRID_CELL_H };
    }
    return (ui_rect){ p.x + 8, p.y + 64 + 8 + i * LIST_ROW, p.w - 16, LIST_ROW };
}

static void open_launcher(int on) {
    d.launcher_open = on;
    d.launcher_sel = 0;
    d.query[0] = 0;
    d.dirty = 1;
}

/* ---- drawing ---------------------------------------------------------------- */
static void draw_cursor(void) {
    int shape = CURSOR_ARROW;
    if (d.drag_kind >= HIT_N) {
        int k = d.drag_kind;
        shape = (k == HIT_E || k == HIT_W) ? CURSOR_WE : (k == HIT_N || k == HIT_S) ? CURSOR_NS
              : (k == HIT_NW || k == HIT_SE) ? CURSOR_NWSE : CURSOR_NESW;
    } else if (!d.drag_kind && !d.launcher_open) {
        int hit;
        if (window_at(d.mouse_x, d.mouse_y, &hit) >= 0) {
            if (hit == HIT_E || hit == HIT_W) shape = CURSOR_WE;
            else if (hit == HIT_N || hit == HIT_S) shape = CURSOR_NS;
            else if (hit == HIT_NW || hit == HIT_SE) shape = CURSOR_NWSE;
            else if (hit == HIT_NE || hit == HIT_SW) shape = CURSOR_NESW;
        }
    }
    if (!d.cursors.handle) { ui_circle(&d.g, (float)d.mouse_x, (float)d.mouse_y, 5, C_INK); return; }
    float hx = d.hot[shape][0], hy = d.hot[shape][1];
    ui_image(&d.g, d.cursors.handle, (float)d.cursors.width, (float)d.cursors.height,
             (ui_rect){ shape * 32.0f, 0, 32, 32 }, (ui_rect){ d.mouse_x - hx, d.mouse_y - hy, 32, 32 }, 0xffffffff);
}

/* App glyph: the app's icon in ink on a faint glass tile (no colour blocks:
 * the aurora is the only colour on screen besides the accent). */
static void app_badge(ui_gfx *g, int app, ui_rect r, ui_font *icons, uint32_t a8) {
    uint32_t icon = app >= 0 ? apps[app].icon : ICON_APPS;
    ui_round(g, r.x, r.y, r.w, r.h, r.w * 0.28f, fade(0x14ffffffu, a8));
    ui_icon(g, icons, icon, r, fade(C_INK, a8));
}

static void draw_windows(uint64_t now) {
    ui_gfx *g = &d.g;
    for (int k = 0; k < d.count; ++k) {
        int index = d.order[k];
        managed *w = &d.windows[index];
        if (w->minimized) continue;
        int active = index == d.focused;
        int fx, fy, fw, fh;
        frame_rect(w, &fx, &fy, &fw, &fh);
        float t = (now - w->opened_us) / 200000.0f;
        if (t > 1) t = 1;
        float ease = 1 - (1 - t) * (1 - t) * (1 - t);
        if (t < 1) d.dirty = 1;
        uint32_t a8 = (uint32_t)(ease * 255);
        float lift = (1 - ease) * 12;
        fy += (int)lift;
        int cy = w->y + (int)lift;
        float rad = w->maximized ? 0 : RADIUS;
        if (decorated(w)) {
            if (!w->maximized) {
                ui_shadow(g, fx, fy + (active ? 18 : 10), fw, fh, rad, active ? 44 : 28,
                          fade(active ? 0x8c000000u : 0x5c000000u, a8));
                /* Hairline, a touch brighter on the focused window. */
                ui_round(g, fx - 1, fy - 1, fw + 2, fh + 2, rad + 1, fade(active ? 0x26ffffffu : 0x14ffffffu, a8));
            }
            ui_round(g, fx, fy, fw, fh, rad, fade(active ? C_GLASS_HI : C_GLASS, a8));
            ui_fill(g, fx, fy + TITLE_H - 1, fw, 1, fade(0x0fffffffu, a8));
            /* Title: left-aligned, quiet; the focused window's in ink. */
            const char *title = w->title[0] ? w->title : (w->app >= 0 ? apps[w->app].name : "Window");
            float max_tw = fw - CAPTION_W * 3 - 40;
            ui_clip_push(g, fx + 16, fy, max_tw, TITLE_H);
            ui_text_box(g, f_title, (ui_rect){ fx + 16, fy, max_tw, TITLE_H - 1 }, 0, fade(active ? C_INK : C_INK3, a8), title);
            ui_clip_pop(g);
            /* Caption controls: ghost squares; the glyph lights on hover and
             * close turns red only under the pointer. */
            int hover_hit = HIT_NONE;
            if (window_at(d.mouse_x, d.mouse_y, &hover_hit) != index) hover_hit = HIT_NONE;
            static const int hits[3] = { HIT_CLOSE, HIT_MAX, HIT_MIN };
            for (int b = 0; b < 3; ++b) {
                ui_rect r = caption_rect(w, b);
                r.y += lift;
                int usable = b != 1 || (w->flags & EMURU_WINDOW_RESIZABLE);
                if (!usable) continue;
                int over = hover_hit == hits[b];
                ui_rect box = { r.x + 3, r.y + 3, 22, 22 };
                if (over) ui_round(g, box.x, box.y, box.w, box.h, 6, fade(b == 0 ? C_DANGER : 0x1fffffffu, a8));
                uint32_t icon = b == 0 ? ICON_CLOSE : b == 1 ? (w->maximized ? ICON_RESTORE : ICON_MAXIMIZE) : ICON_MINIMIZE;
                uint32_t ink = over ? 0xffffffffu : (active ? C_INK2 : C_INK3);
                ui_icon(g, ui_font_get("icons", 14), icon, box, fade(ink, a8));
            }
        }
        /* Client content: the application's GPU image. */
        ui_fill(g, w->x, cy, w->w, w->h, fade(0xff0e131cu, a8));
        if (w->image && w->content_w && w->content_h) {
            uint32_t cw = w->content_w < (uint32_t)w->w ? w->content_w : (uint32_t)w->w;
            uint32_t ch = w->content_h < (uint32_t)w->h ? w->content_h : (uint32_t)w->h;
            float iw = (float)(w->image_w ? w->image_w : cw), ih = (float)(w->image_h ? w->image_h : ch);
            ui_image(g, w->image, iw, ih, (ui_rect){ 0, 0, (float)cw, (float)ch },
                     (ui_rect){ (float)w->x, (float)cy, (float)cw, (float)ch }, fade(0xffffffff, a8));
        }
    }
}

/* Text on a fixed letter spacing (ASCII labels: the day name, the tagline). */
static float spaced_width(const ui_font *f, const char *s, float spacing) {
    float w = 0;
    for (const char *p = s; *p; ++p) w += ui_text_width_n(f, p, 1) + (p[1] ? spacing : 0);
    return w;
}
static void spaced_text(ui_gfx *g, const ui_font *f, float x, float y, uint32_t c, const char *s, float spacing) {
    for (const char *p = s; *p; ++p) x += ui_text_n(g, f, x, y, c, p, 1) + spacing;
}

/* The faint wordmark top-left (opens the main menu) and, top-right, the day
 * spelled out in small spaced capitals above a thin clock. */
static void draw_overlay(void) {
    ui_gfx *g = &d.g;
    float W = (float)d.width;
    float mw = ui_text_width(f_mark, "emuru");
    d.mark_hit = (ui_rect){ 20, 14, mw + 20, 32 };
    int mark_hot = d.mouse_x >= d.mark_hit.x && d.mouse_x < d.mark_hit.x + d.mark_hit.w && d.mouse_y < d.mark_hit.y + d.mark_hit.h;
    ui_circle(g, 32, 30, 3.5f, mark_hot ? C_ACCENT : 0x999d7bffu);
    ui_text(g, f_mark, 42, 30 - (f_mark->ascent - f_mark->descent) * 0.5f - 1, mark_hot ? C_INK : 0x99e9edf2u, "emuru");
    if (!(d.settings.widgets & DESK_W_CLOCK)) { d.clock_hit = (ui_rect){ 0, 0, 0, 0 }; return; }
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char clock[16], day[24];
    strftime(clock, sizeof(clock), "%H:%M", tm);
    strftime(day, sizeof(day), "%A", tm);
    for (char *p = day; *p; ++p) if (*p >= 'a' && *p <= 'z') *p -= 32;
    float right = W - 40;
    float dw = spaced_width(f_day, day, 4);
    float cw = ui_text_width(f_clock, clock);
    spaced_text(g, f_day, right - dw, 30, 0xb3e9edf2u, day, 4);
    ui_text(g, f_clock, right - cw, 46, 0xf2e9edf2u, clock);
    float wmax = cw > dw ? cw : dw;
    d.clock_hit = (ui_rect){ right - wmax - 8, 22, wmax + 16, 46 + (float)f_clock->line_height };
}

static void draw_dock(void) {
    ui_gfx *g = &d.g;
    dock_item items[32];
    float sx, sw;
    int sep;
    int n = dock_layout(items, 32, &sx, &sw, &sep);
    float base = (float)d.height - 18 - DOCK_PAD;          /* item baseline (bottom edge) */
    float top = base - DOCK_ITEM - DOCK_PAD;
    float h = DOCK_ITEM + DOCK_PAD * 2;
    ui_shadow(g, sx, top + 12, sw, h, 18, 36, 0x73000000u);
    ui_round(g, sx - 1, top - 1, sw + 2, h + 2, 19, 0x1fffffffu);
    ui_round(g, sx, top, sw, h, 18, 0xb30b0f16u);
    ui_round(g, sx + 1, top + 1, sw - 2, h * 0.45f, 17, 0x0affffffu);
    d.dock_hover = -1;
    int hovered = -1;
    for (int i = 0; i < n; ++i) {
        if (i == sep && n > sep) ui_fill(g, items[i].x - DOCK_GAP - 1, top + 16, 1, h - 32, 0x1fffffffu);
        ui_rect r = { items[i].x, base - items[i].size, items[i].size, items[i].size };
        int over = d.mouse_x >= r.x && d.mouse_x < r.x + r.w + DOCK_GAP && d.mouse_y >= top - 40 && !d.launcher_open;
        if (over) hovered = i;
        int app = items[i].launcher ? -1 : items[i].app;
        uint32_t icon = app >= 0 ? apps[app].icon : ICON_APPS;
        if (over) ui_round(g, r.x, r.y, r.w, r.h, r.w * 0.28f, 0x14ffffffu);
        ui_icon(g, items[i].size > 52 ? i28 : i24, icon, r, over ? C_INK : C_INK2);
        if (items[i].window >= 0) {
            int focused = items[i].window == d.focused;
            ui_circle(g, r.x + r.w * 0.5f, base + 7, focused ? 2.5f : 2.0f, focused ? C_ACCENT : 0xff6f7a88u);
        }
    }
    if (hovered >= 0) {
        d.dock_hover = hovered;
        const char *label = items[hovered].launcher ? "Launcher" : (items[hovered].app >= 0 ? apps[items[hovered].app].name : "App");
        float tw = ui_text_width(f_small, label) + 20;
        float cx = items[hovered].x + items[hovered].size * 0.5f;
        float ty = base - items[hovered].size - 40;
        ui_shadow(g, cx - tw * 0.5f, ty + 4, tw, 26, 8, 12, 0x66000000u);
        ui_round(g, cx - tw * 0.5f - 1, ty - 1, tw + 2, 28, 9, 0x1fffffffu);
        ui_round(g, cx - tw * 0.5f, ty, tw, 26, 8, 0xf20e131cu);
        ui_text_box(g, f_small, (ui_rect){ cx - tw * 0.5f, ty, tw, 25 }, 1, C_INK, label);
    }
}

static void draw_launcher(void) {
    if (d.launcher_anim <= 0.001f) return;
    ui_gfx *g = &d.g;
    float t = d.launcher_anim, ease = 1 - (1 - t) * (1 - t);
    uint32_t a8 = (uint32_t)(ease * 255);
    ui_fill(g, 0, 0, (float)d.width, (float)d.height, fade(0x66000000u, a8));
    int res[DESK_MAX_APPS];
    int m = launcher_results(res);
    if (d.launcher_sel >= m) d.launcher_sel = m ? m - 1 : 0;
    ui_rect p = launcher_rect(m);
    p.y += (1 - ease) * 16;
    ui_shadow(g, p.x, p.y + 24, p.w, p.h, 18, 56, fade(0x99000000u, a8));
    ui_round(g, p.x - 1, p.y - 1, p.w + 2, p.h + 2, 19, fade(0x24ffffffu, a8));
    ui_round(g, p.x, p.y, p.w, p.h, 18, fade(C_GLASS_HI, a8));
    ui_icon(g, i24, ICON_SEARCH, (ui_rect){ p.x + 16, p.y, 40, 64 }, fade(C_INK2, a8));
    float qx = p.x + 64;
    if (d.query[0]) ui_text_box(g, f_search, (ui_rect){ qx, p.y, p.w - 96, 63 }, 0, fade(C_INK, a8), d.query);
    else ui_text_box(g, f_search, (ui_rect){ qx, p.y, p.w - 96, 63 }, 0, fade(C_INK3, a8), "Search apps");
    float cx = qx + (d.query[0] ? ui_text_width(f_search, d.query) + 1 : 0);
    if ((emuru_time_us() / 530000) % 2 == 0) ui_fill(g, cx, p.y + 20, 2, 24, fade(C_ACCENT, a8));
    ui_fill(g, p.x, p.y + 63, p.w, 1, fade(0x14ffffffu, a8));
    if (!m) {
        char none[96];
        snprintf(none, sizeof(none), "No app named \"%s\"", d.query);
        ui_text_box(g, f_ui, (ui_rect){ p.x + 24, p.y + 72, p.w - 48, 56 }, 0, fade(C_INK3, a8), none);
        return;
    }
    for (int i = 0; i < m && i < (d.query[0] ? 7 : APP_COUNT); ++i) {
        ui_rect r = launcher_item(i, m);
        r.y += (1 - ease) * 16;
        int sel = i == d.launcher_sel;
        int app = res[i];
        if (!d.query[0]) {
            if (sel) ui_round(g, r.x + 8, r.y + 4, r.w - 16, r.h - 8, 12, fade(C_ACCENT_SOFT, a8));
            app_badge(g, app, (ui_rect){ r.x + (r.w - 52) * 0.5f, r.y + 14, 52, 52 }, i28, a8);
            ui_text_box(g, f_small, (ui_rect){ r.x + 4, r.y + 72, r.w - 8, 22 }, 1, fade(sel ? C_INK : C_INK2, a8), apps[app].name);
        } else {
            if (sel) {
                ui_round(g, r.x, r.y + 2, r.w, r.h - 4, 10, fade(C_ACCENT_SOFT, a8));
                ui_round(g, r.x, r.y + 12, 3, r.h - 24, 1.5f, fade(C_ACCENT, a8));
            }
            app_badge(g, app, (ui_rect){ r.x + 12, r.y + 8, 32, 32 }, i20, a8);
            ui_text_box(g, f_ui, (ui_rect){ r.x + 58, r.y, r.w - 160, r.h }, 0, fade(C_INK, a8), apps[app].name);
            if (sel) ui_text_box(g, f_small, (ui_rect){ r.x + r.w - 120, r.y, 108, r.h }, 2, fade(C_INK2, a8), "Enter to open");
        }
    }
}

static void draw_toast(uint64_t now) {
    if (now >= d.toast_until) return;
    ui_gfx *g = &d.g;
    float since = (now - d.toast_from) / 1000000.0f, remaining = (d.toast_until - now) / 1000000.0f;
    float t = fminf(1.0f, fminf(since / 0.25f, remaining / 0.4f));
    t = 1 - (1 - t) * (1 - t);
    uint32_t a = (uint32_t)(t * 255);
    float w = 380, h = 68;
    float x = floorf((d.width - w) * 0.5f), y = 20 - (1 - t) * 12;
    ui_shadow(g, x, y + 12, w, h, 14, 32, fade(0x80000000u, a));
    ui_round(g, x - 1, y - 1, w + 2, h + 2, 15, fade(0x24ffffffu, a));
    ui_round(g, x, y, w, h, 14, fade(C_GLASS_HI, a));
    ui_circle(g, x + 24, y + h * 0.5f, 4, fade(C_ACCENT, a));
    ui_text(g, f_bold, x + 42, y + 13, fade(C_INK, a), d.toast_title);
    ui_text(g, f_small, x + 42, y + 38, fade(C_INK2, a), d.toast_body);
    d.dirty = 1;
}

static desk_style menu_style(void) {
    return (desk_style){ .bg = 0xf5121824u, .border = 0x24ffffffu, .text = C_INK, .dim = C_INK3, .hover = C_ACCENT_SOFT,
                         .accent = C_ACCENT, .shadow = 0x8c000000u, .radius = 12, .row_h = 32, .pad = 6,
                         .font = f_ui, .small = f_small, .icons = i20 };
}

static void apply_settings(void) {
    if (strcmp(d.wallpaper_path, d.settings.wallpaper)) {
        if (d.wallpaper.handle && d.wallpaper.handle != d.own_wallpaper.handle) rl_destroy(d.wallpaper.handle);
        d.wallpaper = d.own_wallpaper;
        snprintf(d.wallpaper_path, sizeof(d.wallpaper_path), "%s", d.settings.wallpaper);
        rl_image_info chosen;
        if (desk_live_is(d.wallpaper_path)) {}   /* drawn by desk_live_draw */
        else if (d.wallpaper_path[0] && load_image(d.wallpaper_path, &chosen, 0) == 0) d.wallpaper = chosen;
    }
    if (d.cursor_dark != d.settings.cursor_dark || !d.cursors.handle) {
        if (d.cursors.handle) rl_destroy(d.cursors.handle);
        memset(&d.cursors, 0, sizeof(d.cursors));
        load_image(desk_cursor_path(&d.settings), &d.cursors, d.hot);
        d.cursor_dark = d.settings.cursor_dark;
    }
    d.dirty = 1;
}

static void open_menu_page(int page, float x, float y) {
    desk_style st = menu_style();
    desk_menu_page(&d.menu, page, apps, app_count, &d.settings, &future_info);
    desk_menu_show(&d.menu, x, y, (float)d.width, (float)d.height, &st);
}

enum { M_W_CLOSE = 500, M_W_MAX, M_W_MIN };
static void open_window_menu(int index, float x, float y) {
    desk_style st = menu_style();
    managed *w = &d.windows[index];
    desk_menu_clear(&d.menu);
    snprintf(d.menu.title, sizeof(d.menu.title), "%s", w->title[0] ? w->title : "Window");
    d.menu_window = index;
    desk_menu_add(&d.menu, M_W_MIN, "Minimize", ICON_MINIMIZE, "super+down");
    desk_menu_add(&d.menu, M_W_MAX, w->maximized ? "Restore" : "Maximize", ICON_MAXIMIZE, "super+up")->enabled =
        (w->flags & EMURU_WINDOW_RESIZABLE) != 0;
    desk_menu_add(&d.menu, M_W_CLOSE, "Close", ICON_CLOSE, "alt+f4")->separator = 1;
    desk_menu_show(&d.menu, x, y, (float)d.width, (float)d.height, &st);
}

static void menu_choose(int id) {
    desk_action act;
    if (desk_menu_act(id, &d.settings, apps, app_count, &act)) {
        switch (act.kind) {
        case DESK_ACT_LAUNCH: launch(act.app); break;
        case DESK_ACT_SETTINGS: apply_settings(); break;
        case DESK_ACT_LOCK: d.lock.locked = 1; break;
        case DESK_ACT_PAGE: apply_settings(); open_menu_page(act.page, d.menu.x, d.menu.y); break;
        case DESK_ACT_MESSAGE: toast("Emuru", act.text); break;
        }
        return;
    }
    managed *w = d.menu_window >= 0 && d.windows[d.menu_window].used ? &d.windows[d.menu_window] : 0;
    if (!w) return;
    if (id == M_W_CLOSE) close_window(w);
    else if (id == M_W_MAX) maximize(w, !w->maximized);
    else if (id == M_W_MIN) minimize(d.menu_window);
}

/* ---- boot title ---------------------------------------------------------------
 * Timeline (seconds):
 *   0.4-1.4  "This is Emuru" rises out of black, "Emuru" in white
 *   1.5-2.6  a band of light sweeps across the line
 *   2.8-3.9  "Emuru" blooms into violet; a soft violet glow gathers behind it
 *   4.1-4.7  the line dissolves
 *   4.6-5.6  the wordmark "emuru" rises, then "the future." beneath it
 *   6.2-7.4  title and black fade away; the scene is underneath */
#define INTRO_SECONDS 7.4f
static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static float smooth(float a, float b, float t) { float x = clamp01((t - a) / (b - a)); return x * x * (3 - 2 * x); }
static uint32_t mix(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        float ca = (float)((a >> shift) & 0xff), cb = (float)((b >> shift) & 0xff);
        out |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << shift;
    }
    return out;
}

static void draw_intro(uint64_t now) {
    ui_gfx *g = &d.g;
    float t = (now - d.intro_start) / 1000000.0f;
    if (t >= INTRO_SECONDS) { d.intro = 0; return; }
    d.dirty = 1;
    float W = (float)d.width, H = (float)d.height;
    ui_fill(g, 0, 0, W, H, fade(0xff000000u, (uint32_t)(255 * (1 - smooth(6.2f, INTRO_SECONDS, t)))));
    /* The line: "This is " in ink-2, "Emuru" white, then violet. */
    float line = smooth(0.4f, 1.4f, t) * (1 - smooth(4.1f, 4.7f, t));
    if (line > 0.001f) {
        const char *lead = "This is ", *name = "Emuru";
        float lw = ui_text_width(f_serif, lead), nw = ui_text_width(f_serif, name);
        float x = floorf((W - lw - nw) * 0.5f);
        float y = floorf(H * 0.5f - f_serif->ascent * 0.6f) + (1 - smooth(0.4f, 1.6f, t)) * 14;
        uint32_t a8 = (uint32_t)(255 * line);
        float bloom = smooth(2.8f, 3.9f, t);
        if (bloom > 0)
            ui_shadow(g, x + lw + 10, y + 10, nw - 20, f_serif->line_height - 20, 40, 70 + 50 * bloom,
                      fade(0x3d9d7bffu, (uint32_t)(a8 * bloom)));
        uint32_t name_colour = mix(0xfff4f6fau, 0xffa98bffu, bloom);
        ui_text(g, f_serif, x, y, fade(0xffa3acb9u, a8), lead);
        ui_text(g, f_serif, x + lw, y, fade(name_colour, a8), name);
        /* The sweep: a soft band of light moving left to right, three nested
         * strips (wide and faint to narrow and bright) clipped over the text. */
        float sweep = (t - 1.5f) / 1.1f;
        if (sweep > 0 && sweep < 1) {
            float span = lw + nw + 240;
            float cx = x - 120 + span * (sweep * sweep * (3 - 2 * sweep));
            static const float widths[3] = { 90, 46, 16 };
            static const uint32_t alphas[3] = { 70, 120, 230 };
            for (int k = 0; k < 3; ++k) {
                ui_clip_push(g, cx - widths[k] * 0.5f, y - 8, widths[k], (float)f_serif->line_height + 16);
                ui_text(g, f_serif, x, y, fade(0xffffffffu, alphas[k] * a8 / 255), lead);
                ui_text(g, f_serif, x + lw, y, fade(0xffffffffu, alphas[k] * a8 / 255), name);
                ui_clip_pop(g);
            }
        }
    }
    /* The wordmark and the promise. */
    float mark = smooth(4.6f, 5.4f, t) * (1 - smooth(6.2f, 7.0f, t));
    if (mark > 0.001f) {
        uint32_t a8 = (uint32_t)(255 * mark);
        float ww = ui_text_width(f_word, "emuru");
        float y = floorf(H * 0.5f - f_word->ascent * 0.75f) + (1 - smooth(4.6f, 5.6f, t)) * 18;
        ui_shadow(g, (W - ww) * 0.5f + 20, y + 20, ww - 40, f_word->line_height - 40, 50, 110, fade(0x2e9d7bffu, a8));
        ui_text(g, f_word, floorf((W - ww) * 0.5f), y, fade(0xffb9a1ffu, a8), "emuru");
        float tag = smooth(5.0f, 5.8f, t) * (1 - smooth(6.2f, 7.0f, t));
        float tw = spaced_width(f_tag, "the future.", 6);
        spaced_text(g, f_tag, floorf((W - tw) * 0.5f), y + f_word->line_height + 6,
                    fade(0xffa3acb9u, (uint32_t)(255 * tag)), "the future.", 6);
    }
}

/* The scene: the live aurora with the baked mountain lake over it; the
 * whole baked scene when the GPU cannot run the live sky. */
static void draw_scene(uint64_t now) {
    ui_gfx *g = &d.g;
    float W = (float)d.width, H = (float)d.height;
    if (d.wallpaper_path[0]) {
        if (desk_live_draw(d.wallpaper_path, g, 0, 0, W, H, W, H, now)) d.dirty = 1;
        else if (d.wallpaper.handle)
            ui_image(g, d.wallpaper.handle, (float)d.wallpaper.width, (float)d.wallpaper.height,
                     (ui_rect){ 0, 0, (float)d.wallpaper.width, (float)d.wallpaper.height }, (ui_rect){ 0, 0, W, H }, 0xffffffff);
        return;
    }
    if (d.range.handle && desk_live_draw(DESK_LIVE_AURORA, g, 0, 0, W, H, W, H, now)) {
        d.dirty = 1;
        ui_image(g, d.range.handle, (float)d.range.width, (float)d.range.height,
                 (ui_rect){ 0, 0, (float)d.range.width, (float)d.range.height }, (ui_rect){ 0, 0, W, H }, 0xffffffff);
    } else if (d.own_wallpaper.handle) {
        ui_image(g, d.own_wallpaper.handle, (float)d.own_wallpaper.width, (float)d.own_wallpaper.height,
                 (ui_rect){ 0, 0, (float)d.own_wallpaper.width, (float)d.own_wallpaper.height }, (ui_rect){ 0, 0, W, H }, 0xffffffff);
    }
}

static void render(void) {
    uint64_t now = emuru_time_us();
    ui_gfx *g = &d.g;
    /* A screenshot renders this frame offscreen instead of presenting it. */
    rl_image capture_target = d.capture_pending ? desk_capture_target(d.width, d.height) : 0;
    d.capture_pending = 0;
    ui_gfx_begin(g, capture_target ? capture_target : d.display, d.width, d.height, 1, 0xff05080du);
    draw_scene(now);
    draw_windows(now);
    draw_overlay();
    draw_dock();
    draw_launcher();
    draw_toast(now);
    desk_style st = menu_style();
    desk_menu_draw(g, &d.menu, d.mouse_x, d.mouse_y, &st);
    if (d.lock.locked) {
        st.bg = 0xff0b0f16u;
        desk_lock_draw(g, &d.lock, (float)d.width, (float)d.height, &st, f_clock, now);
        d.dirty = 1;
    }
    if (d.intro) draw_intro(now);
    if (!capture_target && !d.intro) draw_cursor();
    ui_gfx_end(g);
    if (capture_target) {
        char path[160];
        if (desk_capture_save(path, sizeof(path)) == 0) toast("Screenshot saved", path);
        else toast("Screenshot failed", "the GPU could not read the frame back");
        d.dirty = 1;
        return;
    }
    rl_display_present();
}

/* ---- input ------------------------------------------------------------------ */
static void post_pointer(managed *w, uint32_t kind, uint32_t code, int value) {
    emuru_event e;
    memset(&e, 0, sizeof(e));
    e.kind = kind;
    e.x = d.mouse_x - w->x;
    e.y = d.mouse_y - w->y;
    e.code = code;
    e.value = value;
    e.modifiers = d.modifiers;
    emuru_compositor_post(w->id, &e);
}

static int point_in(ui_rect r) {
    return d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= r.y && d.mouse_y < r.y + r.h;
}

static void activate_app(int app, int window) {
    if (window < 0) { launch(app); return; }
    managed *w = &d.windows[window];
    if (w->minimized) { w->minimized = 0; w->opened_us = emuru_time_us(); focus(window); }
    else if (d.focused == window) minimize(window);
    else focus(window);
}

static void launcher_run(int index) {
    int res[DESK_MAX_APPS];
    int m = launcher_results(res);
    if (index >= 0 && index < m) {
        int app = res[index];
        open_launcher(0);
        activate_app(app, -1);
    }
}

static void press(void) {
    uint64_t now = emuru_time_us();
    if (d.intro) { d.intro_start = now - (uint64_t)(6.2f * 1000000); return; }   /* skip to the fade */
    if (d.lock.locked) return;
    if (d.menu.open) {
        int id = desk_menu_click(&d.menu, d.mouse_x, d.mouse_y);
        if (id >= 0) menu_choose(id);
        d.dirty = 1;
        return;
    }
    if (!d.launcher_open && point_in(d.mark_hit) && window_at(d.mouse_x, d.mouse_y, &(int){0}) < 0) {
        open_menu_page(DESK_PAGE_MAIN, d.mark_hit.x, d.mark_hit.y + d.mark_hit.h + 6);
        return;
    }
    if (!d.launcher_open && d.clock_hit.w > 0 && point_in(d.clock_hit) && window_at(d.mouse_x, d.mouse_y, &(int){0}) < 0) {
        launch(app_by_command("calendar"));
        return;
    }
    if (d.launcher_open) {
        int res[DESK_MAX_APPS];
        int m = launcher_results(res);
        for (int i = 0; i < m && i < (d.query[0] ? 7 : APP_COUNT); ++i)
            if (point_in(launcher_item(i, m))) { launcher_run(i); return; }
        if (!point_in(launcher_rect(m))) open_launcher(0);
        return;
    }
    if (d.dock_hover >= 0 && in_dock_zone()) {
        dock_item items[32];
        float sx, sw;
        int sep;
        int n = dock_layout(items, 32, &sx, &sw, &sep);
        if (d.dock_hover < n) {
            dock_item *it = &items[d.dock_hover];
            static desk_tapper tap;
            /* One tap or click opens; a double tap must not open and then
             * minimise again. */
            if (!desk_tap(&tap, it->launcher ? -100 : it->app, d.mouse_x, d.mouse_y, now, d.settings.double_click_ms))
                return;
            if (it->launcher) open_launcher(1);
            else if (it->app >= 0) activate_app(it->app, it->window);
        }
        return;
    }
    int hit;
    int index = window_at(d.mouse_x, d.mouse_y, &hit);
    if (index >= 0) {
        managed *w = &d.windows[index];
        focus(index);
        d.press_hit = hit;
        d.press_window = index;
        if (hit == HIT_CLIENT) {
            d.capture = index;
            post_pointer(w, EMURU_EVENT_BUTTON, EMURU_BUTTON_LEFT, 1);
            return;
        }
        if (hit == HIT_TITLE) {
            if (d.last_click_target == index + 1000 && now - d.last_click_us < (uint64_t)d.settings.double_click_ms * 1000 &&
                (w->flags & EMURU_WINDOW_RESIZABLE)) {
                maximize(w, !w->maximized);
                d.last_click_us = 0;
                return;
            }
            d.last_click_target = index + 1000;
            d.last_click_us = now;
        }
        if (hit == HIT_TITLE || hit >= HIT_N) {
            d.drag_kind = hit;
            d.drag_window = index;
            d.drag_x = d.mouse_x; d.drag_y = d.mouse_y;
            d.drag_wx = w->x; d.drag_wy = w->y; d.drag_ww = w->w; d.drag_wh = w->h;
        }
        return;
    }
    focus(-1);
}

static void release(void) {
    if (d.capture >= 0 && d.windows[d.capture].used)
        post_pointer(&d.windows[d.capture], EMURU_EVENT_BUTTON, EMURU_BUTTON_LEFT, 0);
    d.capture = -1;
    if (d.press_window >= 0 && d.windows[d.press_window].used && !d.drag_kind) {
        int hit;
        int index = window_at(d.mouse_x, d.mouse_y, &hit);
        managed *w = &d.windows[d.press_window];
        if (index == d.press_window && hit == d.press_hit) {
            if (hit == HIT_CLOSE) close_window(w);
            else if (hit == HIT_MAX && (w->flags & EMURU_WINDOW_RESIZABLE)) maximize(w, !w->maximized);
            else if (hit == HIT_MIN) minimize(d.press_window);
        }
    }
    if (d.drag_kind == HIT_TITLE && d.drag_window >= 0) {
        managed *w = &d.windows[d.drag_window];
        if (d.mouse_y <= 2 && (w->flags & EMURU_WINDOW_RESIZABLE)) maximize(w, 1);
    }
    d.drag_kind = 0;
    d.press_window = -1;
    d.press_hit = HIT_NONE;
    d.dirty = 1;
}

static void motion(void) {
    if (d.launcher_open) {
        int res[DESK_MAX_APPS];
        int m = launcher_results(res);
        for (int i = 0; i < m && i < (d.query[0] ? 7 : APP_COUNT); ++i)
            if (point_in(launcher_item(i, m))) d.launcher_sel = i;
        return;
    }
    if (d.drag_kind && d.drag_window >= 0) {
        managed *w = &d.windows[d.drag_window];
        int dx = d.mouse_x - d.drag_x, dy = d.mouse_y - d.drag_y;
        if (d.drag_kind == HIT_TITLE) {
            if (w->maximized && (abs(dx) > 4 || abs(dy) > 4)) {
                float fraction = (float)d.drag_x / d.width;
                maximize(w, 0);
                w->x = d.mouse_x - (int)(w->w * fraction);
                w->y = d.mouse_y + TITLE_H / 2;
                d.drag_wx = w->x; d.drag_wy = w->y; d.drag_x = d.mouse_x; d.drag_y = d.mouse_y;
                return;
            }
            if (!w->maximized) {
                w->x = d.drag_wx + dx;
                w->y = d.drag_wy + dy;
                if (w->y < MENU_H + TITLE_H) w->y = MENU_H + TITLE_H;
                if (w->y > (int)d.height - 24) w->y = (int)d.height - 24;
            }
        } else {
            int x = d.drag_wx, y = d.drag_wy, ww = d.drag_ww, hh = d.drag_wh;
            int k = d.drag_kind;
            int min_w = (int)(w->min_w ? w->min_w : 160), min_h = (int)(w->min_h ? w->min_h : 100);
            if (k == HIT_E || k == HIT_NE || k == HIT_SE) ww += dx;
            if (k == HIT_S || k == HIT_SE || k == HIT_SW) hh += dy;
            if (k == HIT_W || k == HIT_NW || k == HIT_SW) { ww -= dx; if (ww < min_w) ww = min_w; x = d.drag_wx + d.drag_ww - ww; }
            if (k == HIT_N || k == HIT_NW || k == HIT_NE) { hh -= dy; if (hh < min_h) hh = min_h; y = d.drag_wy + d.drag_wh - hh; }
            if (ww < min_w) ww = min_w;
            if (hh < min_h) hh = min_h;
            if (ww != w->w || hh != w->h) { w->w = ww; w->h = hh; configure(w); }
            w->x = x; w->y = y;
        }
        return;
    }
    if (d.capture >= 0 && d.windows[d.capture].used) {
        post_pointer(&d.windows[d.capture], EMURU_EVENT_MOTION, 0, 0);
        return;
    }
    int hit;
    int index = window_at(d.mouse_x, d.mouse_y, &hit);
    if (index >= 0 && hit == HIT_CLIENT && !in_dock_zone())
        post_pointer(&d.windows[index], EMURU_EVENT_MOTION, 0, 0);
}

static void key(const emuru_input_event *e) {
    int pressed = e->value != 0;
    uint32_t code = e->code;
    if (d.intro) {
        uint64_t now = emuru_time_us();
        if (pressed && now - d.intro_start < (uint64_t)(6.2f * 1000000)) d.intro_start = now - (uint64_t)(6.2f * 1000000);
        return;
    }
    /* Print Screen (or Super+Shift+S) saves a screenshot; never while locked. */
    if (pressed && !d.lock.locked &&
        (code == 99 || ((e->modifiers & EMURU_MOD_META) && (e->modifiers & EMURU_MOD_SHIFT) && code == 31))) {
        d.capture_pending = 1;
        d.dirty = 1;
        return;
    }
    if (d.lock.locked) {
        if (pressed) desk_lock_key(&d.lock, code, emuru_key_text(code, e->modifiers));
        d.dirty = 1;
        return;
    }
    if (d.menu.open && pressed && code != EMURU_KEY_LEFTMETA && code != EMURU_KEY_RIGHTMETA) {
        int id = desk_menu_key(&d.menu, code);
        if (id >= 0) menu_choose(id);
        d.dirty = 1;
        return;
    }
    if (code == EMURU_KEY_LEFTMETA || code == EMURU_KEY_RIGHTMETA) {
        if (pressed) { d.meta_down = 1; d.meta_used = 0; }
        else {
            if (d.meta_down && !d.meta_used) open_launcher(!d.launcher_open);
            d.meta_down = 0;
        }
        return;
    }
    if (pressed && d.launcher_open) {
        int res[DESK_MAX_APPS];
        int m = launcher_results(res);
        size_t len = strlen(d.query);
        int cols = d.query[0] ? 1 : GRID_COLS;
        if (code == EMURU_KEY_ESC) open_launcher(0);
        else if (desk_query_edit(d.query, sizeof(d.query), code, e->modifiers)) d.launcher_sel = 0;
        else if (code == EMURU_KEY_ENTER || code == EMURU_KEY_KPENTER) launcher_run(d.launcher_sel);
        else if (code == EMURU_KEY_DOWN) { if (d.launcher_sel + cols < m) d.launcher_sel += cols; }
        else if (code == EMURU_KEY_UP) { if (d.launcher_sel - cols >= 0) d.launcher_sel -= cols; }
        else if (code == EMURU_KEY_RIGHT || code == EMURU_KEY_TAB) { if (m) d.launcher_sel = (d.launcher_sel + 1) % m; }
        else if (code == EMURU_KEY_LEFT) { if (m) d.launcher_sel = (d.launcher_sel + m - 1) % m; }
        else {
            uint32_t text = emuru_key_text(code, e->modifiers);
            if (text >= 32 && text < 127 && len + 1 < sizeof(d.query)) { d.query[len] = (char)text; d.query[len + 1] = 0; d.launcher_sel = 0; }
        }
        d.dirty = 1;
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_ALT) && code == EMURU_KEY_F4) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        if (d.focused >= 0) close_window(&d.windows[d.focused]);
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_ALT) && code == EMURU_KEY_TAB) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        for (int k = 0; k < d.count; ++k) {
            int index = d.order[k];
            if (index != d.focused) { d.windows[index].minimized = 0; focus(index); break; }
        }
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_META)) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        d.meta_used = 1;
        if (code == EMURU_KEY_ENTER) launch(app_by_command("terminal"));
        else if (code == 38) d.lock.locked = 1;                 /* L */
        else if (code == EMURU_KEY_UP && d.focused >= 0) maximize(&d.windows[d.focused], 1);
        else if (code == EMURU_KEY_DOWN && d.focused >= 0) {
            if (d.windows[d.focused].maximized) maximize(&d.windows[d.focused], 0); else minimize(d.focused);
        }
        d.dirty = 1;
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_CTRL) && (e->modifiers & EMURU_MOD_ALT) && code == 20 /* T */) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        launch(app_by_command("terminal"));
        return;
    }
    if (d.focused >= 0 && d.windows[d.focused].used) {
        emuru_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = EMURU_EVENT_KEY;
        ev.code = code;
        ev.value = e->value;
        ev.modifiers = e->modifiers;
        ev.text = pressed ? emuru_key_text(code, e->modifiers) : 0;
        if (pressed && (code == EMURU_KEY_ENTER || code == EMURU_KEY_KPENTER)) ev.text = '\n';
        if (pressed && code == EMURU_KEY_TAB) ev.text = '\t';
        emuru_compositor_post(d.windows[d.focused].id, &ev);
    }
}

static void wheel(int delta) {
    if (d.launcher_open) return;
    int hit;
    int index = window_at(d.mouse_x, d.mouse_y, &hit);
    if (index >= 0 && hit == HIT_CLIENT) post_pointer(&d.windows[index], EMURU_EVENT_WHEEL, 0, delta);
}

/* ------------------------------------------------------------------------------ */
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    memset(&d, 0, sizeof(d));
    d.focused = -1;
    d.capture = -1;
    d.press_window = -1;
    d.dock_focus = -1;
    d.dock_hover = -1;
    rl_device_info info;
    if (rl_query(&info) || info.backend == RL_BACKEND_NONE) {
        printf("future: no Rayleigh device\n");
        return 1;
    }
    d.backend = (int)info.backend;
    int acquired = 0;
    for (int attempt = 0; attempt < 60 && !acquired; ++attempt) {
        if (!rl_display_acquire(&d.display, &d.width, &d.height) && !emuru_compositor_claim()) acquired = 1;
        else emuru_sleep_us(100000);
    }
    if (!acquired) { printf("future: display busy\n"); return 1; }
    ui_gfx_init(&d.g);
    ui_theme_remap(0);
    f_ui = ui_font_get("ui", 15);
    f_bold = ui_font_get("ui-bold", 15);
    f_small = ui_font_get("ui", 13);
    f_title = ui_font_get("ui", 13);
    f_search = ui_font_get("ui", 24);
    i20 = ui_font_get("icons", 20);
    i24 = ui_font_get("icons", 24);
    i28 = ui_font_get("icons", 30);
    f_clock = ui_font_get("display", 64);
    f_day = ui_font_get("ui-bold", 11);
    f_mark = ui_font_get("ui-bold", 15);
    f_serif = ui_font_get("instrument-serif", 96);
    f_word = ui_font_get("ui-bold", 128);
    f_tag = ui_font_get("display", 30);
    app_count = desk_apps_load(apps, DESK_MAX_APPS);
    for (int p = 0; p < PINNED_COUNT; ++p) pinned[p] = app_by_command(pinned_commands[p]);
    load_image("/system/rices/future/assets/wallpaper.img", &d.own_wallpaper, 0);
    load_image("/system/rices/future/assets/range.img", &d.range, 0);
    d.wallpaper = d.own_wallpaper;
    desk_settings_load(&d.settings, FUTURE_WIDGETS);
    d.cursor_dark = -1;
    d.wallpaper_path[0] = 0;
    apply_settings();
    d.mouse_x = (int)d.width / 2;
    d.mouse_y = (int)d.height / 2;
    emuru_system_query(&d.sys);
    printf("EMURU: desktop online %ux%u backend=%u rice=future\n", d.width, d.height, info.backend);
    /* The boot title plays once, when the session is young; switching rices
     * later goes straight to the desktop. */
    if (d.sys.uptime_us < 120ull * 1000000) { d.intro = 1; d.intro_start = emuru_time_us(); }
    else toast("Future", "Tap Super to search apps.");
    d.dirty = 1;
    uint64_t last_reap = 0, last_clock = 0, last_paint = 0;
    for (;;) {
        emuru_input_event events[64];
        int animating = d.launcher_anim != (d.launcher_open ? 1.0f : 0.0f) || d.dock_focus >= 0 || d.intro;
        uint64_t timeout = d.dirty || animating ? 4000 : 50000;
        int n = emuru_compositor_wait_input(events, 64, timeout);
        for (int i = 0; i < n; ++i) {
            emuru_input_event *e = &events[i];
            d.modifiers = e->modifiers;
            switch (e->kind) {
            case EMURU_INPUT_POINTER:
                d.mouse_x = e->x; d.mouse_y = e->y;
                motion();
                break;
            case EMURU_INPUT_BUTTON:
                d.mouse_x = e->x; d.mouse_y = e->y;
                if (e->code == EMURU_BUTTON_LEFT) {
                    d.buttons = e->value;
                    if (e->value) press(); else release();
                } else if (e->code == EMURU_BUTTON_RIGHT && !d.lock.locked) {
                    int hit;
                    int index = window_at(d.mouse_x, d.mouse_y, &hit);
                    if (index >= 0 && hit == HIT_CLIENT && !d.menu.open)
                        post_pointer(&d.windows[index], EMURU_EVENT_BUTTON, EMURU_BUTTON_RIGHT, e->value);
                    else if (e->value && d.menu.open)
                        d.menu.open = 0;
                    else if (e->value && index >= 0)
                        open_window_menu(index, (float)d.mouse_x, (float)d.mouse_y);
                    else if (e->value && !d.launcher_open && !in_dock_zone() && !d.intro)
                        open_menu_page(DESK_PAGE_MAIN, (float)d.mouse_x, (float)d.mouse_y);
                }
                break;
            case EMURU_INPUT_WHEEL: wheel(e->value); break;
            case EMURU_INPUT_KEY: if (d.lock.locked || !desk_session_key(e->code, e->modifiers, e->value)) key(e); break;
            }
            d.dirty = 1;
        }
        sync_windows();
        uint64_t now = emuru_time_us();
        /* Launcher fade and dock magnification ease toward their targets. */
        float target = d.launcher_open ? 1.0f : 0.0f;
        if (d.launcher_anim != target) {
            d.launcher_anim += d.launcher_open ? 0.14f : -0.14f;
            if (d.launcher_anim > 1) d.launcher_anim = 1;
            if (d.launcher_anim < 0) d.launcher_anim = 0;
            d.dirty = 1;
        }
        if (in_dock_zone()) {
            float mx = (float)d.mouse_x;
            d.dock_focus = d.dock_focus < 0 ? mx : d.dock_focus + (mx - d.dock_focus) * 0.35f;
            if (fabsf(d.dock_focus - mx) > 0.5f) d.dirty = 1;
        } else if (d.dock_focus >= 0) {
            d.dock_focus = -1;
            d.dirty = 1;
        }
        if (d.launcher_open) d.dirty = 1;       /* caret blink */
        if (now - last_reap > 500000) { reap_children(); last_reap = now; }
        if (desk_settings_poll(&d.settings, FUTURE_WIDGETS, now)) apply_settings();
        desk_note note;
        if (desk_notify_poll(&note, now >= d.toast_until, now)) toast(note.title[0] ? note.title : note.app, note.body);
        if (desk_capture_requested(now)) { d.capture_pending = 1; d.dirty = 1; }
        if (now - last_clock > 1000000) { last_clock = now; emuru_system_query(&d.sys); d.dirty = 1; }
        if (d.dirty && now - last_paint >= 15000) {
            last_paint = now;
            d.dirty = 0;
            render();
        }
    }
}
