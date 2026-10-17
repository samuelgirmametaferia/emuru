/* Harbor: a calm, light Emuru desktop.
 *
 * Floating windows over a topographic wallpaper, a thin menu bar that names
 * the focused app and shows live machine counters, a magnifying dock, and a
 * search-first launcher (tap Super). Everything is composited in one Rayleigh
 * command buffer per frame; applications render into their own images.
 *
 * Design rules: one accent (cobalt), Instrument Sans for every label, an 8px
 * spacing grid, window tops and all floating panels rounded (10 / 14 / 18),
 * every label at WCAG AA contrast or better against what it sits on.
 *
 * Keys: Super = launcher, Super+Enter = terminal, Super+Up/Down = maximize /
 *       restore-or-minimize, Super+L = lock, Alt+Tab = cycle, Alt+F4 = close.
 * Right-click the desktop for widgets, wallpaper and power, a title bar for
 * window actions. Every dock item and launcher tile opens on a single click
 * or tap.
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
#define MENU_H 30
#define TITLE_H 38
#define BORDER 1
#define RESIZE_GRIP 6
#define CAPTION_W 36
#define DOCK_ITEM 48
#define DOCK_GAP 10
#define DOCK_PAD 10
#define DOCK_RESERVE 88          /* bottom band kept clear for the dock */
#define RADIUS 10

enum { CURSOR_ARROW, CURSOR_IBEAM, CURSOR_WE, CURSOR_NS, CURSOR_NWSE, CURSOR_NESW, CURSOR_HAND, CURSOR_BUSY };
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_MIN, HIT_MAX, HIT_CLOSE,
       HIT_N, HIT_S, HIT_E, HIT_W, HIT_NE, HIT_NW, HIT_SE, HIT_SW };

/* Palette (literal; the desktop does not go through the theme remap). */
#define C_INK     0xff1b1f24u      /* primary text: 15:1 on panels */
#define C_INK2    0xff4a525du      /* secondary text: 7.4:1 on panels */
#define C_INK3    0xff5f6773u      /* tertiary text: >= 5:1 on panels */
#define C_PANEL   0xfff7f8fau
#define C_PANEL2  0xfff1f3f5u
#define C_LINE    0xffd9dee4u
#define C_ACCENT  0xff2a55c4u      /* cobalt: white text on it is 6.6:1 */
#define C_ACCENT_SOFT 0xffe9eefbu
#define C_DANGER  0xffd64545u
#define C_SHADOW  0x1b2a4au        /* shadows are tinted toward the paper's blue */

static uint32_t kit_darken(uint32_t c) {
    uint32_t r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
    return (c & 0xff000000u) | ((r * 4 / 5) << 16) | ((g * 4 / 5) << 8) | (b * 4 / 5);
}
static uint32_t with_alpha(uint32_t rgb, uint32_t a) { return (rgb & 0x00ffffffu) | ((a & 0xff) << 24); }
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
    float power_x;
    int capture_pending;      /* render the next frame into a screenshot */
    float clock_x0, clock_x1;   /* date and time in the menu bar: opens Calendar */
} d;

#define HARBOR_WIDGETS 0
static const desk_rice_info harbor_info = { "harbor", "Harbor survey map", DESK_W_BAR_STATS, 0 };

static ui_font *f_ui, *f_bold, *f_small, *f_title, *f_search, *f_menu, *f_menu_bold;
static ui_font *i16, *i20, *i24, *i28;

/* ---- helpers ------------------------------------------------------------- */
static int load_image(const char *path, rl_image_info *out, uint8_t hot[8][2]) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char magic[4];
    uint32_t wh[2];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "EIMG", 4) || fread(wh, 4, 2, f) != 2) { fclose(f); return -1; }
    if (rl_image_create(wh[0], wh[1], RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, out)) { fclose(f); return -1; }
    size_t bytes = (size_t)wh[0] * wh[1] * 4, got = 0;
    while (got < bytes) {     /* chunked: one large read may be capped by the file layer */
        size_t n = fread((char *)out->pixels + got, 1, bytes - got > 65536 ? 65536 : bytes - got, f);
        if (!n) break;
        got += n;
    }
    if (hot) fread(hot, 1, 16, f);
    fclose(f);
    rl_upload(out->handle, 0, 0, 0, 0);
    return 0;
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
    emuru_log("harbor: launch %s -> %ld", apps[app].exec, r);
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

/* App glyph: a rounded square in the app colour with a soft top sheen. */
static void app_badge(ui_gfx *g, int app, ui_rect r, ui_font *icons, uint32_t a8) {
    float rad = r.w * 0.24f;
    uint32_t color = app >= 0 ? apps[app].color : 0xff3b4350;
    uint32_t icon = app >= 0 ? apps[app].icon : ICON_APPS;
    ui_round(g, r.x, r.y, r.w, r.h, rad, fade(color, a8));
    ui_round(g, r.x, r.y, r.w, r.h * 0.5f, rad, fade(0x1affffff, a8));
    ui_icon(g, icons, icon, r, fade(0xffffffff, a8));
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
                ui_shadow(g, fx, fy + (active ? 14 : 8), fw, fh, rad, active ? 36 : 22,
                          fade(with_alpha(C_SHADOW, active ? 0x5c : 0x38), a8));
                ui_round(g, fx - 0.5f, fy - 0.5f, fw + 1, fh + 1, rad + 0.5f, fade(active ? 0x2e1b2a4a : 0x221b2a4a, a8));
            }
            uint32_t bar = active ? C_PANEL : C_PANEL2;
            ui_round(g, fx, fy, fw, TITLE_H + rad, rad, fade(bar, a8));
            ui_fill(g, fx, fy + TITLE_H - 1, fw, 1, fade(C_LINE, a8));
            /* Title: centred, semibold; app badge to the left of it. */
            const char *title = w->title[0] ? w->title : (w->app >= 0 ? apps[w->app].name : "Window");
            float tw = ui_text_width(f_title, title);
            float max_tw = fw - CAPTION_W * 3 * 2 - 40;
            if (tw > max_tw) tw = max_tw;
            float tx = floorf(fx + (fw - tw) * 0.5f);
            if (w->app >= 0) app_badge(g, w->app, (ui_rect){ tx - 26, fy + (TITLE_H - 18) * 0.5f, 18, 18 }, i16, active ? a8 : a8 * 160 / 255);
            ui_clip_push(g, tx, fy, max_tw, TITLE_H);
            ui_text_box(g, f_title, (ui_rect){ tx, fy, tw + 2, TITLE_H - 1 }, 0, fade(active ? C_INK : C_INK3, a8), title);
            ui_clip_pop(g);
            /* Caption controls: three 14 px dots on one baseline. Neutral at
             * rest; when the pointer is over the title bar they take their
             * colours (close, zoom, minimise) and the hovered one shows its
             * glyph, so the bar stays calm until you reach for it. */
            int hover_hit = HIT_NONE;
            if (window_at(d.mouse_x, d.mouse_y, &hover_hit) != index) hover_hit = HIT_NONE;
            int over_bar = hover_hit == HIT_TITLE || hover_hit == HIT_CLOSE || hover_hit == HIT_MAX || hover_hit == HIT_MIN;
            static const int hits[3] = { HIT_CLOSE, HIT_MAX, HIT_MIN };
            static const uint32_t colors[3] = { 0xffe5534b, 0xff3fa66b, 0xffe2a93b };
            for (int b = 0; b < 3; ++b) {
                ui_rect r = caption_rect(w, b);
                r.y += lift;
                int resizable = (w->flags & EMURU_WINDOW_RESIZABLE) != 0;
                float cx = r.x + r.w * 0.5f, cyy = r.y + r.h * 0.5f;
                uint32_t fill = active ? 0xffd3d9e0 : 0xffe1e5ea;
                if (over_bar && (b != 1 || resizable)) fill = colors[b];
                if (hover_hit == hits[b] && d.buttons) fill = kit_darken(fill);
                ui_circle(g, cx, cyy, 7.5f, fade(0x221b2a4a, a8));
                ui_circle(g, cx, cyy, 7.0f, fade(fill, a8));
                if (hover_hit == hits[b] && (b != 1 || resizable)) {
                    uint32_t icon = b == 0 ? ICON_CLOSE : b == 1 ? (w->maximized ? ICON_RESTORE : ICON_MAXIMIZE) : ICON_MINIMIZE;
                    ui_icon(g, ui_font_get("icons", 11), icon, (ui_rect){ cx - 7, cyy - 7, 14, 14 }, fade(0xcc000000u, a8));
                }
            }
        }
        /* Client content: the application's GPU image. */
        ui_fill(g, w->x, cy, w->w, w->h, fade(0xffffffff, a8));
        if (w->image && w->content_w && w->content_h) {
            uint32_t cw = w->content_w < (uint32_t)w->w ? w->content_w : (uint32_t)w->w;
            uint32_t ch = w->content_h < (uint32_t)w->h ? w->content_h : (uint32_t)w->h;
            float iw = (float)(w->image_w ? w->image_w : cw), ih = (float)(w->image_h ? w->image_h : ch);
            ui_image(g, w->image, iw, ih, (ui_rect){ 0, 0, (float)cw, (float)ch },
                     (ui_rect){ (float)w->x, (float)cy, (float)cw, (float)ch }, fade(0xffffffff, a8));
        }
    }
}

static float menu_text_left(ui_gfx *g, float right, ui_font *f, uint32_t c, const char *s) {
    float w = ui_text_width(f, s);
    ui_text_box(g, f, (ui_rect){ right - w, 0, w + 1, MENU_H - 1 }, 0, c, s);
    return right - w;
}

static void draw_menubar(void) {
    ui_gfx *g = &d.g;
    float W = (float)d.width;
    ui_fill(g, 0, 0, W, MENU_H, 0xd8f7f8fa);
    ui_fill(g, 0, MENU_H - 1, W, 1, 0x1f1b2a4a);
    /* Mark: a cobalt rounded square holding a white horizon line. */
    ui_round(g, 16, (MENU_H - 16) * 0.5f, 16, 16, 4, C_ACCENT);
    ui_fill(g, 20, MENU_H * 0.5f + 1, 8, 2, 0xffffffff);
    ui_circle(g, 24, MENU_H * 0.5f - 2.5f, 2, 0xffffffff);
    float x = 42;
    x += ui_text(g, f_menu_bold, x, (MENU_H - f_menu_bold->ascent - f_menu_bold->descent) * 0.5f, C_INK, "Emuru") + 20;
    const char *app = "Desktop";
    if (d.focused >= 0 && d.windows[d.focused].used) {
        managed *w = &d.windows[d.focused];
        app = w->app >= 0 ? apps[w->app].name : (w->title[0] ? w->title : "Window");
    }
    ui_text_box(g, f_menu, (ui_rect){ x, 0, 320, MENU_H - 1 }, 0, C_INK2, app);
    /* Right: date and time, then the session chip that opens the power menu.
     * Live counters are the optional "bar-stats" widget. */
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char clock[16], day[32], s[48];
    strftime(clock, sizeof(clock), "%H:%M", tm);
    strftime(day, sizeof(day), "%a %d %b", tm);
    float r = W - 10;
    const char *who = desk_user();
    float chip_w = ui_text_width(f_menu, who) + 40;
    d.power_x = r - chip_w;
    int hot = d.mouse_y < MENU_H && d.mouse_x >= d.power_x;
    if (hot) ui_round(g, r - chip_w, 3, chip_w, MENU_H - 6, 7, 0x141b2a4a);
    ui_icon(g, i16, ICON_PERSON, (ui_rect){ r - chip_w + 6, 0, 22, MENU_H }, C_INK2);
    ui_text_box(g, f_menu, (ui_rect){ r - chip_w + 30, 0, chip_w - 34, MENU_H - 1 }, 0, C_INK, who);
    r -= chip_w + 14;
    if (d.mouse_y < MENU_H && d.mouse_x >= d.clock_x0 && d.mouse_x < d.clock_x1)
        ui_round(g, d.clock_x0, 3, d.clock_x1 - d.clock_x0, MENU_H - 6, 7, 0x141b2a4a);
    d.clock_x1 = r + 6;
    r = menu_text_left(g, r, f_menu_bold, C_INK, clock) - 10;
    r = menu_text_left(g, r, f_menu, C_INK2, day) - 24;
    d.clock_x0 = r + 18;
    if (!(d.settings.widgets & DESK_W_BAR_STATS)) return;
    uint64_t used_mb = (d.sys.memory_total - d.sys.memory_free) >> 20;
    snprintf(s, sizeof(s), "%llu MB in use", (unsigned long long)used_mb);
    r = menu_text_left(g, r, f_menu, C_INK2, s) - 24;
    snprintf(s, sizeof(s), "%u CPUs  \xc2\xb7  %u processes", d.sys.cpus, d.sys.processes);
    menu_text_left(g, r, f_menu, C_INK2, s);
}

static void draw_dock(void) {
    ui_gfx *g = &d.g;
    dock_item items[32];
    float sx, sw;
    int sep;
    int n = dock_layout(items, 32, &sx, &sw, &sep);
    float base = (float)d.height - 14 - DOCK_PAD;          /* item baseline (bottom edge) */
    float top = base - DOCK_ITEM - DOCK_PAD;
    float h = DOCK_ITEM + DOCK_PAD * 2;
    ui_shadow(g, sx, top + 10, sw, h, 18, 30, with_alpha(C_SHADOW, 0x40));
    ui_round(g, sx - 1, top - 1, sw + 2, h + 2, 19, 0x2a1b2a4a);
    ui_round(g, sx, top, sw, h, 18, 0xe6fbfcfd);
    ui_round(g, sx + 1, top + 1, sw - 2, h * 0.5f, 17, 0x40ffffff);
    d.dock_hover = -1;
    int hovered = -1;
    for (int i = 0; i < n; ++i) {
        if (i == sep && n > sep) ui_fill(g, items[i].x - DOCK_GAP - 1, top + 14, 1, h - 28, 0x331b2a4a);
        ui_rect r = { items[i].x, base - items[i].size, items[i].size, items[i].size };
        if (d.mouse_x >= r.x && d.mouse_x < r.x + r.w + DOCK_GAP && d.mouse_y >= top - 40 && !d.launcher_open) hovered = i;
        app_badge(g, items[i].launcher ? -1 : items[i].app, r, items[i].size > 56 ? i28 : i24, 255);
        if (items[i].window >= 0) {
            int focused = items[i].window == d.focused;
            ui_circle(g, r.x + r.w * 0.5f, base + 6, 2.5f, focused ? C_ACCENT : 0xff59616c);
        }
    }
    if (hovered >= 0) {
        d.dock_hover = hovered;
        /* Tooltip above the hovered item. */
        const char *label = items[hovered].launcher ? "Launcher" : (items[hovered].app >= 0 ? apps[items[hovered].app].name : "App");
        float tw = ui_text_width(f_small, label) + 20;
        float cx = items[hovered].x + items[hovered].size * 0.5f;
        float ty = base - items[hovered].size - 38;
        ui_shadow(g, cx - tw * 0.5f, ty + 4, tw, 26, 8, 10, with_alpha(C_SHADOW, 0x30));
        ui_round(g, cx - tw * 0.5f, ty, tw, 26, 8, 0xf01b1f24);
        ui_text_box(g, f_small, (ui_rect){ cx - tw * 0.5f, ty, tw, 25 }, 1, 0xffffffff, label);
    }
}

static void draw_launcher(void) {
    if (d.launcher_anim <= 0.001f) return;
    ui_gfx *g = &d.g;
    float t = d.launcher_anim, ease = 1 - (1 - t) * (1 - t);
    uint32_t a8 = (uint32_t)(ease * 255);
    ui_fill(g, 0, 0, (float)d.width, (float)d.height, fade(0x3a1b2a4a, a8));
    int res[DESK_MAX_APPS];
    int m = launcher_results(res);
    if (d.launcher_sel >= m) d.launcher_sel = m ? m - 1 : 0;
    ui_rect p = launcher_rect(m);
    p.y += (1 - ease) * 16;
    ui_shadow(g, p.x, p.y + 20, p.w, p.h, 16, 48, fade(with_alpha(C_SHADOW, 0x60), a8));
    ui_round(g, p.x - 1, p.y - 1, p.w + 2, p.h + 2, 17, fade(0x2a1b2a4a, a8));
    ui_round(g, p.x, p.y, p.w, p.h, 16, fade(0xfffcfdfe, a8));
    /* Search field. */
    ui_icon(g, i24, ICON_SEARCH, (ui_rect){ p.x + 16, p.y, 40, 64 }, fade(C_INK2, a8));
    float qx = p.x + 64;
    if (d.query[0]) ui_text_box(g, f_search, (ui_rect){ qx, p.y, p.w - 96, 63 }, 0, fade(C_INK, a8), d.query);
    else ui_text_box(g, f_search, (ui_rect){ qx, p.y, p.w - 96, 63 }, 0, fade(C_INK3, a8), "Search apps");
    float cx = qx + (d.query[0] ? ui_text_width(f_search, d.query) + 1 : 0);
    if ((emuru_time_us() / 530000) % 2 == 0) ui_fill(g, cx, p.y + 20, 2, 24, fade(C_ACCENT, a8));
    ui_fill(g, p.x, p.y + 63, p.w, 1, fade(0xffe3e7ec, a8));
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
            if (sel) ui_round(g, r.x, r.y + 2, r.w, r.h - 4, 10, fade(C_ACCENT, a8));
            app_badge(g, app, (ui_rect){ r.x + 12, r.y + 8, 32, 32 }, i20, a8);
            ui_text_box(g, f_ui, (ui_rect){ r.x + 58, r.y, r.w - 160, r.h }, 0, fade(sel ? 0xffffffff : C_INK, a8), apps[app].name);
            if (sel) ui_text_box(g, f_small, (ui_rect){ r.x + r.w - 120, r.y, 108, r.h }, 2, fade(0xffdfe6f7, a8), "Enter to open");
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
    float w = 360, h = 72;
    float x = d.width - w - 16, y = MENU_H + 12 - (1 - t) * 12;
    ui_shadow(g, x, y + 10, w, h, 14, 28, fade(with_alpha(C_SHADOW, 0x48), a));
    ui_round(g, x - 1, y - 1, w + 2, h + 2, 15, fade(0x261b2a4a, a));
    ui_round(g, x, y, w, h, 14, fade(0xfffcfdfe, a));
    ui_round(g, x + 16, y + 18, 36, 36, 9, fade(C_ACCENT, a));
    ui_icon(g, i20, ICON_INFO, (ui_rect){ x + 16, y + 18, 36, 36 }, fade(0xffffffff, a));
    ui_text(g, f_bold, x + 66, y + 14, fade(C_INK, a), d.toast_title);
    ui_text(g, f_small, x + 66, y + 40, fade(C_INK2, a), d.toast_body);
    d.dirty = 1;
}

static desk_style menu_style(void) {
    return (desk_style){ .bg = 0xfffcfdfe, .border = 0x2a1b2a4a, .text = C_INK, .dim = C_INK3, .hover = C_ACCENT_SOFT,
                         .accent = C_ACCENT, .shadow = with_alpha(C_SHADOW, 0x50), .radius = 10, .row_h = 32, .pad = 6,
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
    desk_menu_page(&d.menu, page, apps, app_count, &d.settings, &harbor_info);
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

static void render(void) {
    uint64_t now = emuru_time_us();
    ui_gfx *g = &d.g;
    /* A screenshot renders this frame offscreen instead of presenting it. */
    rl_image capture_target = d.capture_pending ? desk_capture_target(d.width, d.height) : 0;
    d.capture_pending = 0;
    ui_gfx_begin(g, capture_target ? capture_target : d.display, d.width, d.height, 1, 0xffdfe7ee);
    if (desk_live_draw(d.wallpaper_path, g, 0, 0, (float)d.width, (float)d.height, (float)d.width, (float)d.height, now)) {
        d.dirty = 1;
    } else if (d.wallpaper.handle)
        ui_image(g, d.wallpaper.handle, (float)d.wallpaper.width, (float)d.wallpaper.height,
                 (ui_rect){ 0, 0, (float)d.wallpaper.width, (float)d.wallpaper.height },
                 (ui_rect){ 0, 0, (float)d.width, (float)d.height }, 0xffffffff);
    draw_windows(now);
    draw_menubar();
    draw_dock();
    draw_launcher();
    draw_toast(now);
    desk_style st = menu_style();
    desk_menu_draw(g, &d.menu, d.mouse_x, d.mouse_y, &st);
    if (d.lock.locked) {
        st.bg = 0xffe9eef3;
        desk_lock_draw(g, &d.lock, (float)d.width, (float)d.height, &st, ui_font_get("ui-bold", 72), now);
        d.dirty = 1;
    }
    if (!capture_target) draw_cursor();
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
    if (d.lock.locked) return;
    if (d.menu.open) {
        int id = desk_menu_click(&d.menu, d.mouse_x, d.mouse_y);
        if (id >= 0) menu_choose(id);
        d.dirty = 1;
        return;
    }
    if (d.mouse_y < MENU_H && d.power_x > 0 && d.mouse_x >= d.power_x) {
        open_menu_page(DESK_PAGE_POWER, d.power_x - 120, MENU_H + 4);
        return;
    }
    if (d.mouse_y < MENU_H && d.mouse_x >= d.clock_x0 && d.mouse_x < d.clock_x1) {
        launch(app_by_command("calendar"));
        return;
    }
    if (d.mouse_y < MENU_H && d.mouse_x < 110) {
        open_menu_page(DESK_PAGE_MAIN, 10, MENU_H + 4);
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
        if (d.mouse_y <= MENU_H && (w->flags & EMURU_WINDOW_RESIZABLE)) maximize(w, 1);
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
        printf("harbor: no Rayleigh device\n");
        return 1;
    }
    d.backend = (int)info.backend;
    int acquired = 0;
    for (int attempt = 0; attempt < 60 && !acquired; ++attempt) {
        if (!rl_display_acquire(&d.display, &d.width, &d.height) && !emuru_compositor_claim()) acquired = 1;
        else emuru_sleep_us(100000);
    }
    if (!acquired) { printf("harbor: display busy\n"); return 1; }
    ui_gfx_init(&d.g);
    ui_theme_remap(0);
    f_ui = ui_font_get("ui", 16);
    f_bold = ui_font_get("ui-bold", 15);
    f_small = ui_font_get("ui", 13);
    f_title = ui_font_get("ui-bold", 14);
    f_search = ui_font_get("ui", 24);
    f_menu = ui_font_get("ui", 14);
    f_menu_bold = ui_font_get("ui-bold", 14);
    i16 = ui_font_get("icons", 16);
    i20 = ui_font_get("icons", 20);
    i24 = ui_font_get("icons", 24);
    i28 = ui_font_get("icons", 30);
    app_count = desk_apps_load(apps, DESK_MAX_APPS);
    for (int p = 0; p < PINNED_COUNT; ++p) pinned[p] = app_by_command(pinned_commands[p]);
    load_image("/system/rices/harbor/assets/wallpaper.img", &d.own_wallpaper, 0);
    d.wallpaper = d.own_wallpaper;
    desk_settings_load(&d.settings, HARBOR_WIDGETS);
    d.cursor_dark = -1;
    d.wallpaper_path[0] = 0;
    apply_settings();
    d.mouse_x = (int)d.width / 2;
    d.mouse_y = (int)d.height / 2;
    emuru_system_query(&d.sys);
    printf("EMURU: desktop online %ux%u backend=%u rice=harbor\n", d.width, d.height, info.backend);
    toast("Welcome to Harbor", "Tap Super to search apps.");
    d.dirty = 1;
    uint64_t last_reap = 0, last_clock = 0, last_paint = 0;
    for (;;) {
        emuru_input_event events[64];
        int animating = d.launcher_anim != (d.launcher_open ? 1.0f : 0.0f) || d.dock_focus >= 0;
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
                    else if (e->value && !d.launcher_open && !in_dock_zone())
                        open_menu_page(d.mouse_y < MENU_H ? DESK_PAGE_POWER : DESK_PAGE_MAIN, (float)d.mouse_x,
                                       d.mouse_y < MENU_H ? MENU_H + 4 : (float)d.mouse_y);
                }
                break;
            case EMURU_INPUT_WHEEL: wheel(e->value); break;
            case EMURU_INPUT_KEY: key(e); break;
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
        if (desk_settings_poll(&d.settings, HARBOR_WIDGETS, now)) apply_settings();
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
