/* Lupine — the Emuru desktop.
 *
 * A tiling compositor for bare metal. There is no taskbar and no Start menu:
 * a status line carries workspaces and live kernel counters, windows tile
 * automatically (and float on demand), and a command palette launches
 * everything. Every pixel is composited on the GPU through Rayleigh in one
 * command buffer per frame; applications render into their own images.
 *
 * Keys: Super = palette, Super+Enter = terminal, Super+1..9 = workspace,
 *       Super+Shift+1..9 = send window, Super+T = tile/float, Super+F = zoom,
 *       Super+J/K = focus, Super+Q = close, Super+L = lock, Alt+F4 = close.
 * Right-click the desktop for apps, widgets, wallpaper and power; right-click
 * a title bar for window actions. Workspaces grow as you use them.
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
#define BAR_H 32
#define TITLE_H 28
#define BORDER 1
#define GAP 8
#define RESIZE_GRIP 6
#define CAPTION_W 32
#define MAX_WS 9

enum { CURSOR_ARROW, CURSOR_IBEAM, CURSOR_WE, CURSOR_NS, CURSOR_NWSE, CURSOR_NESW, CURSOR_HAND, CURSOR_BUSY };
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_MIN, HIT_MAX, HIT_CLOSE,
       HIT_N, HIT_S, HIT_E, HIT_W, HIT_NE, HIT_NW, HIT_SE, HIT_SW };

/* Palette (avoid exact legacy-palette values so the theme remap leaves it be). */
#define C_BG      0xff0b0d10u
#define C_BAR     0xff0f1216u
#define C_PANEL   0xff14181cu
#define C_LINE    0xff2a2f36u
#define C_LINE2   0xff3a414au
#define C_TEXT    0xffe9e4d9u
#define C_DIM     0xffa3aab2u      /* secondary text: 7.9:1 on C_BG */
#define C_FAINT   0xff7d858eu      /* tertiary text, still WCAG AA (>= 4.8:1 on bar and panels) */
#define C_AMBER   0xffd8a658u
#define C_TEAL    0xff5fb8a7u
#define C_RED     0xffe06c5bu
#define C_GREEN   0xff7fbf8au
#define C_HOVER   0xff1b2025u
#define C_TITLE_A 0xff1c2127u      /* focused title bar */
#define C_EDGE_A  0xffb98d45u      /* focused frame: amber, one step down */
#define MAX_GHOSTS 8

/* Scales a colour's own alpha by a8/255 (UI_ALPHA would replace it). */
static uint32_t fade(uint32_t c, uint32_t a8) {
    uint32_t a = ((c >> 24) * a8 + 127) / 255;
    return (c & 0x00ffffffu) | (a << 24);
}

/* Apps declare themselves in /system/apps/<name>.app (desk.h). */
static desk_app apps[DESK_MAX_APPS];
static int app_count;
#define APP_COUNT app_count

typedef struct {
    int used;
    emuru_window id;
    uint64_t owner;
    int x, y, w, h;          /* client rectangle in screen space */
    int float_x, float_y, float_w, float_h;
    int maximized, ws, seq, vis_sent, small;
    uint32_t image, image_w, image_h, content_w, content_h, flags, min_w, min_h;
    uint64_t serial;
    char title[64];
    int app;
    uint64_t opened_us;
} managed;

typedef struct { int x, y, w, h; uint64_t at; int float_layer; } ghost;

static struct {
    rl_image display;
    uint32_t width, height;
    ui_gfx g;
    rl_image_info cursors;
    uint8_t hot[8][2];
    managed windows[MAX_WINDOWS];
    int order[MAX_WINDOWS];  /* z order, bottom first */
    int count, focused, next_seq;
    int mouse_x, mouse_y, buttons;
    uint32_t modifiers;
    int drag_kind, drag_window, drag_x, drag_y, drag_wx, drag_wy, drag_ww, drag_wh;
    int capture, press_hit, press_window;
    int ws, tiling;
    int palette_open, palette_sel;
    char query[64];
    uint64_t last_click_us;
    int last_click_target;
    uint64_t toast_until, toast_from;
    char toast_title[64], toast_body[128];
    int dirty, backend;
    uint64_t launched[64];    /* pids of apps we started, with their app index */
    int launched_app[64], launched_gone[64];
    int launched_count;
    int meta_down, meta_used;
    emuru_system_info sys;
    uint64_t sys_us, fps_us;
    int frames, fps;
    uint8_t *wolf;            /* halftone frames: wolf_count * rows * cols tones */
    int wolf_cols, wolf_rows, wolf_count;
    ghost ghosts[MAX_GHOSTS];
    int palette_top;
    int hover_bar;            /* 0 none, 1 wordmark, 2.. workspaces, 20 mode, 21 power */
    desk_settings settings;
    desk_menu menu;
    desk_lock lock;
    rl_image_info wallpaper;
    char wallpaper_path[128];
    int cursor_dark;
    float power_x;            /* left edge of the power chip */
    int menu_window;          /* window a title-bar menu acts on */
} d;

#define LUPINE_WIDGETS (DESK_W_CLOCK | DESK_W_STATS | DESK_W_KEYS)

static ui_font *f_ui, *f_bold, *f_small, *f_big, *f_clock, *i14, *i16, *i20;

/* ---- helpers --------------------------------------------------------------- */
static void toast(const char *title, const char *body) {
    emuru_strlcpy(d.toast_title, title, sizeof(d.toast_title));
    emuru_strlcpy(d.toast_body, body, sizeof(d.toast_body));
    d.toast_from = emuru_time_us();
    d.toast_until = d.toast_from + 4200000;
    d.dirty = 1;
}

static int load_image(const char *path, rl_image_info *out, uint8_t hot[8][2]) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char magic[4];
    uint32_t wh[2];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "EIMG", 4) || fread(wh, 4, 2, f) != 2) { fclose(f); return -1; }
    if (rl_image_create(wh[0], wh[1], RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, out)) { fclose(f); return -1; }
    fread(out->pixels, 1, (size_t)wh[0] * wh[1] * 4, f);
    if (hot) fread(hot, 1, 16, f);
    fclose(f);
    rl_upload(out->handle, 0, 0, 0, 0);
    return 0;
}

/* Halftone wolf (bake.py -> wolf.py --dots): "EDOT" u32 cols rows frames,
 * then one tone byte per square cell per frame. */
static void load_wolf(void) {
    FILE *f = fopen("/system/rices/lupine/assets/wolf.dots", "r");
    if (!f) return;
    char magic[4];
    uint32_t dims[3];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "EDOT", 4) || fread(dims, 4, 3, f) != 3 ||
        !dims[0] || !dims[1] || !dims[2] || dims[0] > 512 || dims[1] > 512 || dims[2] > 64) { fclose(f); return; }
    size_t bytes = (size_t)dims[0] * dims[1] * dims[2], got = 0;
    d.wolf = malloc(bytes);
    if (!d.wolf) { fclose(f); return; }
    while (got < bytes) {     /* chunked: one large read may be capped by the file layer */
        size_t n = fread(d.wolf + got, 1, bytes - got > 32768 ? 32768 : bytes - got, f);
        if (!n) break;
        got += n;
    }
    fclose(f);
    if (got != bytes) { free(d.wolf); d.wolf = 0; return; }
    d.wolf_cols = (int)dims[0];
    d.wolf_rows = (int)dims[1];
    d.wolf_count = (int)dims[2];
}

static void launch(int app) {
    if (app < 0 || app >= app_count) return;
    emuru_process process;
    long r = desk_launch(&apps[app], "", &process);
    emuru_log("lupine: launch %s -> %ld", apps[app].exec, r);
    if (r < 0) {
        char body[128];
        snprintf(body, sizeof(body), "%s: %s (%ld)", apps[app].command,
                 r == EMURU_EPERM ? "not permitted" : "out of processes or memory", r);
        toast("cannot start", body);
        return;
    }
    if (d.launched_count < 64) {
        d.launched_app[d.launched_count] = app;
        d.launched_gone[d.launched_count] = 0;
        d.launched[d.launched_count++] = process.pid;
    }
    emuru_object_close(process.output.token);
    if (process.control) emuru_object_close(process.control);
}

static int app_by_command(const char *command) {
    for (int i = 0; i < app_count; ++i) if (!strcmp(apps[i].command, command)) return i;
    return -1;
}

/* Collects launched apps that have exited. An app is reaped on the poll
 * after the one that first saw it gone, never while its thread may still be
 * leaving the CPU. */
static void reap_children(void) {
    static emuru_process_info list[128];
    int n = emuru_system_processes(list, 128);
    if (n < 0 || n >= 128) return;
    for (int i = 0; i < d.launched_count; ++i) {
        int alive = 0;
        for (int j = 0; j < n; ++j) if (list[j].pid == d.launched[i]) alive = 1;
        if (alive) { d.launched_gone[i] = 0; continue; }
        if (!d.launched_gone[i]++) continue;
        emuru_process_wait(d.launched[i]);
        emuru_process_reap(d.launched[i]);
        --d.launched_count;
        d.launched[i] = d.launched[d.launched_count];
        d.launched_app[i] = d.launched_app[d.launched_count];
        d.launched_gone[i] = d.launched_gone[d.launched_count];
        --i;
    }
}

/* Which app owns a window: the one we launched with that pid, otherwise
 * (started from a shell, say) the app whose program the owning process runs. */
static int app_for_owner(uint64_t owner) {
    for (int i = 0; i < d.launched_count; ++i) if (d.launched[i] == owner) return d.launched_app[i];
    static emuru_process_info list[128];
    int n = emuru_system_processes(list, 128);
    for (int j = 0; j < n; ++j) {
        if (list[j].pid != owner) continue;
        for (int i = 0; i < APP_COUNT; ++i) {
            const char *base = strrchr(apps[i].exec, '/');
            if (!strcmp(list[j].name, base ? base + 1 : apps[i].exec)) return i;
        }
    }
    return -1;
}

/* ---- windows ------------------------------------------------------------- */
static int find_window(emuru_window id) {
    for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used && d.windows[i].id == id) return i;
    return -1;
}

static int visible(const managed *w) { return w->used && w->ws == d.ws; }
static int decorated(const managed *w) { return !(w->flags & EMURU_WINDOW_UNDECORATED); }
static int resizable(const managed *w) { return (w->flags & EMURU_WINDOW_RESIZABLE) != 0; }
static int work_y(void) { return BAR_H; }
static int work_h(void) { return (int)d.height - BAR_H; }

/* Utility-sized floating windows sit above the tiled layer. */
static int is_float_layer(const managed *w) { return d.tiling && w->small; }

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

static void focus_top_visible(int except) {
    for (int k = d.count - 1; k >= 0; --k) {
        int i = d.order[k];
        if (i != except && visible(&d.windows[i])) { focus(i); return; }
    }
    d.focused = -1;
}

static void configure(managed *w) {
    emuru_compositor_configure(w->id, (uint32_t)w->w, (uint32_t)w->h, 0);
}

static void frame_rect(const managed *w, int *x, int *y, int *fw, int *fh) {
    int title = decorated(w) ? TITLE_H : 0;
    int border = decorated(w) ? BORDER : 0;
    *x = w->x - border;
    *y = w->y - title - border;
    *fw = w->w + border * 2;
    *fh = w->h + title + border * 2;
}

static void set_frame(managed *w, int fx, int fy, int fw, int fh) {
    int title = decorated(w) ? TITLE_H : 0;
    int border = decorated(w) ? BORDER : 0;
    int nw = fw - border * 2, nh = fh - title - border * 2;
    int sized = nw != w->w || nh != w->h;
    w->x = fx + border;
    w->y = fy + title + border;
    w->w = nw;
    w->h = nh;
    if (sized) configure(w);
}

/* Master/stack layout of the current workspace. Fixed-size windows float. */
static void layout(void) {
    managed *tiled[MAX_WINDOWS];
    int n = 0;
    for (int i = 0; i < MAX_WINDOWS; ++i) {
        managed *w = &d.windows[i];
        if (visible(w) && resizable(w) && decorated(w) && !w->small) tiled[n++] = w;
    }
    for (int i = 1; i < n; ++i) {            /* insertion sort by creation order */
        managed *key = tiled[i];
        int j = i - 1;
        while (j >= 0 && tiled[j]->seq > key->seq) { tiled[j + 1] = tiled[j]; --j; }
        tiled[j + 1] = key;
    }
    int ax = GAP, ay = work_y() + GAP, aw = (int)d.width - GAP * 2, ah = work_h() - GAP * 2;
    int grid = n >= 5;
    int cols = 1;
    while (cols * cols < n) cols++;
    int rows = (n + cols - 1) / cols;
    for (int i = 0; i < n; ++i) {
        managed *w = tiled[i];
        if (w->maximized) {
            set_frame(w, 0, work_y(), (int)d.width, work_h());
            continue;
        }
        if (grid) {
            int row = i / cols, col = i % cols;
            int in_row = (row == rows - 1) ? n - row * cols : cols;   /* stretch last row */
            int cw = (aw - GAP * (in_row - 1)) / in_row, ch = (ah - GAP * (rows - 1)) / rows;
            set_frame(w, ax + col * (cw + GAP), ay + row * (ch + GAP), cw, ch);
            continue;
        }
        if (n == 1) { set_frame(w, ax, ay, aw, ah); continue; }
        int master_w = (aw - GAP) * 56 / 100;
        if (i == 0) { set_frame(w, ax, ay, master_w, ah); continue; }
        int stack_n = n - 1;
        int each = (ah - GAP * (stack_n - 1)) / stack_n;
        int sy = ay + (i - 1) * (each + GAP);
        int sh = (i == n - 1) ? ay + ah - sy : each;
        set_frame(w, ax + master_w + GAP, sy, aw - master_w - GAP, sh);
    }
}

static void apply_floating(managed *w) {
    if (w->maximized) { set_frame(w, 0, work_y(), (int)d.width, work_h()); return; }
    set_frame(w, w->float_x, w->float_y, w->float_w, w->float_h);
}

/* Tell clients when nothing of them can be seen so they stop animating. */
static void sync_visibility(void) {
    int top_zoom = -1;
    for (int k = 0; k < d.count; ++k) {
        managed *w = &d.windows[d.order[k]];
        if (visible(w) && w->maximized) top_zoom = d.order[k];
    }
    for (int i = 0; i < MAX_WINDOWS; ++i) {
        managed *w = &d.windows[i];
        if (!w->used) continue;
        int vis = visible(w);
        if (vis && top_zoom >= 0 && top_zoom != i) {
            /* Covered by a zoomed window above it in z order. */
            int pi = -1, pz = -1;
            for (int k = 0; k < d.count; ++k) { if (d.order[k] == i) pi = k; if (d.order[k] == top_zoom) pz = k; }
            if (pz > pi) vis = 0;
        }
        if (w->vis_sent != vis + 1) {
            w->vis_sent = vis + 1;
            emuru_event e;
            memset(&e, 0, sizeof(e));
            e.kind = EMURU_EVENT_VISIBLE;
            e.value = vis;
            emuru_compositor_post(w->id, &e);
        }
    }
}

static void relayout(void) {
    if (d.tiling) layout();
    for (int i = 0; i < MAX_WINDOWS; ++i) {
        managed *w = &d.windows[i];
        if (!visible(w)) continue;
        if (!d.tiling || !resizable(w) || !decorated(w)) {
            if (w->maximized || d.tiling == 0) apply_floating(w);
        }
    }
    d.dirty = 1;
}

static void remember_float(managed *w) {
    int fx, fy, fw, fh;
    frame_rect(w, &fx, &fy, &fw, &fh);
    w->float_x = fx; w->float_y = fy; w->float_w = fw; w->float_h = fh;
}

/* Fixed count from settings, or dynamic: every occupied workspace plus one
 * empty one to move into, never fewer than two. */
static int ws_count(void) {
    if (d.settings.workspaces > 0) return d.settings.workspaces;
    int top = d.ws;
    for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used && d.windows[i].ws > top) top = d.windows[i].ws;
    int n = top + 2;
    if (n < 2) n = 2;
    return n > MAX_WS ? MAX_WS : n;
}

static void switch_workspace(int ws) {
    if (ws < 0 || ws >= ws_count() || ws == d.ws) return;
    d.ws = ws;
    d.focused = -1;
    focus_top_visible(-1);
    relayout();
}

static void send_to_workspace(int ws) {
    if (d.focused < 0 || ws < 0 || ws >= ws_count()) return;
    managed *w = &d.windows[d.focused];
    w->ws = ws;
    int moved = d.focused;
    d.focused = -1;
    focus_top_visible(moved);
    relayout();
}

static void close_window(managed *w) {
    emuru_event e;
    memset(&e, 0, sizeof(e));
    e.kind = EMURU_EVENT_CLOSE;
    emuru_compositor_post(w->id, &e);
}

static void toggle_zoom(managed *w) {
    w->maximized = !w->maximized;
    w->opened_us = emuru_time_us();
    relayout();
}

static void sync_windows(void) {
    static emuru_window_info infos[MAX_WINDOWS];
    int n = emuru_compositor_list(infos, MAX_WINDOWS);
    if (n < 0) return;
    int changed = 0;
    for (int i = 0; i < MAX_WINDOWS; ++i) {
        if (!d.windows[i].used) continue;
        int alive = 0;
        for (int j = 0; j < n; ++j) if (infos[j].window == d.windows[i].id) alive = 1;
        if (!alive) {
            if (visible(&d.windows[i])) {
                int gx, gy, gw, gh;
                frame_rect(&d.windows[i], &gx, &gy, &gw, &gh);
                int slot = 0;
                for (int k = 1; k < MAX_GHOSTS; ++k) if (d.ghosts[k].at < d.ghosts[slot].at) slot = k;
                d.ghosts[slot] = (ghost){ gx, gy, gw, gh, emuru_time_us(), is_float_layer(&d.windows[i]) };
            }
            d.windows[i].used = 0;
            int pos = -1;
            for (int k = 0; k < d.count; ++k) if (d.order[k] == i) pos = k;
            if (pos >= 0) { for (int k = pos; k < d.count - 1; ++k) d.order[k] = d.order[k + 1]; d.count--; }
            if (d.focused == i) { d.focused = -1; focus_top_visible(i); }
            if (d.capture == i) d.capture = -1;
            changed = 1;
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
            w->app = app_for_owner(w->owner);
            w->w = (int)infos[j].width;
            w->h = (int)infos[j].height;
            w->ws = d.ws;
            w->seq = d.next_seq++;
            w->flags = infos[j].flags;
            w->small = w->w < 600;       /* utility-sized apps float, centred */
            int cascade = (d.count % 6) * 26;
            int fw = w->w + 2, fh = w->h + TITLE_H + 2;
            if (fw > (int)d.width - 80) fw = (int)d.width - 80;
            if (fh > work_h() - 60) fh = work_h() - 60;
            w->float_w = fw; w->float_h = fh;
            w->float_x = ((int)d.width - fw) / 2 - 60 + cascade;
            w->float_y = work_y() + (work_h() - fh) / 2 - 20 + cascade;
            w->opened_us = emuru_time_us();
            d.order[d.count++] = index;
            set_frame(w, w->float_x, w->float_y, fw, fh);
            focus(index);
            changed = 1;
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
    }
    if (changed) relayout();
}

/* Hit test a window frame at (x, y). */
static int hit_window(const managed *w, int x, int y) {
    int fx, fy, fw, fh;
    frame_rect(w, &fx, &fy, &fw, &fh);
    int grip = (!d.tiling && resizable(w) && !w->maximized) ? RESIZE_GRIP : 0;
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
        int right = fx + fw - BORDER;
        if (x >= right - CAPTION_W) return HIT_CLOSE;
        if (x >= right - CAPTION_W * 2 && resizable(w)) return HIT_MAX;
        return HIT_TITLE;
    }
    if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) return HIT_CLIENT;
    return HIT_TITLE;
}


static int window_at(int x, int y, int *hit) {
    for (int layer = 1; layer >= 0; --layer) {
        for (int k = d.count - 1; k >= 0; --k) {
            managed *w = &d.windows[d.order[k]];
            if (!visible(w) || is_float_layer(w) != layer) continue;
            int h = hit_window(w, x, y);
            if (h != HIT_NONE) { *hit = h; return d.order[k]; }
        }
    }
    *hit = HIT_NONE;
    return -1;
}

/* ---- command palette ------------------------------------------------------ */
typedef struct { const char *label, *hint; int kind, arg; uint32_t icon; } entry;
enum { E_APP, E_TILE, E_ZOOM, E_CLOSE, E_RICE, E_WS, E_LOCK, E_POWER, E_REBOOT };
static const char *rice_names[] = { "lupine", "harbor", "windows" };

static int palette_entries(entry *out, int max) {
    int n = 0;
    for (int i = 0; i < APP_COUNT && n < max; ++i)
        out[n++] = (entry){ apps[i].name, apps[i].command, E_APP, i, apps[i].icon };
    if (n < max) out[n++] = (entry){ "Toggle tiling / floating", "super+t", E_TILE, 0, ICON_GRID };
    if (n < max) out[n++] = (entry){ "Zoom focused window", "super+f", E_ZOOM, 0, ICON_MAXIMIZE };
    if (n < max) out[n++] = (entry){ "Close focused window", "super+q", E_CLOSE, 0, ICON_CLOSE };
    static char names[MAX_WS][32], hints[MAX_WS][16];
    for (int i = 0; i < ws_count() && n < max; ++i) {
        snprintf(names[i], sizeof(names[i]), "Go to workspace %d", i + 1);
        snprintf(hints[i], sizeof(hints[i]), "super+%d", i + 1);
        out[n++] = (entry){ names[i], hints[i], E_WS, i, ICON_DESKTOP };
    }
    for (int i = 0; i < 3 && n < max; ++i) {
        static const char *labels[] = { "Switch rice: lupine", "Switch rice: harbor", "Switch rice: windows" };
        out[n++] = (entry){ labels[i], "rice", E_RICE, i, ICON_PALETTE };
    }
    if (n < max) out[n++] = (entry){ "Lock screen", "super+l", E_LOCK, 0, ICON_LOCK };
    if (n < max) out[n++] = (entry){ "Restart", "power", E_REBOOT, 0, ICON_REFRESH };
    if (n < max) out[n++] = (entry){ "Shut down", "power", E_POWER, 0, ICON_POWER };
    return n;
}

static int palette_filter(entry *all, int n, entry *out) {
    int m = 0;
    for (int i = 0; i < n; ++i) {
        if (!d.query[0] || emuru_strcasestr(all[i].label, d.query) || emuru_strcasestr(all[i].hint, d.query))
            out[m++] = all[i];
    }
    return m;
}

static void write_rice(const char *name) {
    FILE *f = fopen("/home/system/.rice", "w");
    if (!f) return;
    fwrite(name, 1, strlen(name), f);
    fclose(f);
}

static void run_entry(const entry *e) {
    d.palette_open = 0;
    d.query[0] = 0;
    switch (e->kind) {
    case E_APP: launch(e->arg); break;
    case E_TILE:
        d.tiling = !d.tiling;
        toast(d.tiling ? "tiling" : "floating", d.tiling ? "windows are arranged automatically" : "drag and resize freely");
        relayout();
        break;
    case E_ZOOM: if (d.focused >= 0) toggle_zoom(&d.windows[d.focused]); break;
    case E_CLOSE: if (d.focused >= 0) close_window(&d.windows[d.focused]); break;
    case E_WS: switch_workspace(e->arg); break;
    case E_RICE: write_rice(rice_names[e->arg]); toast("rice", "switching desktop..."); break;
    case E_LOCK: d.lock.locked = 1; break;
    case E_POWER: case E_REBOOT: {
        char why[160];
        if (desk_power(e->kind == E_POWER ? DESK_POWER_OFF : DESK_POWER_REBOOT, why, sizeof(why)) < 0) toast("power", why);
        break;
    }
    }
    d.dirty = 1;
}

/* ---- menus, settings, lock --------------------------------------------------- */
enum {
    M_APP = 100, M_WIDGET = 200, M_WALL_NONE = 299, M_WALL = 300, M_RICE = 340,
    M_LOCK = 400, M_REBOOT, M_OFF, M_SETTINGS, M_CURSOR, M_PAGE_WIDGETS, M_PAGE_WALL, M_PAGE_RICE,
    M_TERMINAL, M_FILES, M_W_CLOSE = 500, M_W_ZOOM, M_W_FLOAT, M_W_WS = 510,
};
static char walls[16][64];
static int wall_count;

static desk_style menu_style(void) {
    return (desk_style){ .bg = C_PANEL, .border = C_LINE2, .text = C_TEXT, .dim = C_DIM, .hover = 0xff232930,
                         .accent = C_AMBER, .shadow = 0xa0000000, .radius = 0, .row_h = 30, .pad = 6,
                         .font = f_ui, .small = f_small, .icons = i16 };
}

static void scan_wallpapers(void) {
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/assets", entries, 64);
    wall_count = 0;
    for (long i = 0; i < n && wall_count < 16; ++i)
        if (!strncmp(entries[i].name, "wall-", 5)) snprintf(walls[wall_count++], sizeof(walls[0]), "%s", entries[i].name);
}

static void apply_settings(void) {
    if (strcmp(d.wallpaper_path, d.settings.wallpaper)) {
        if (d.wallpaper.handle) { rl_destroy(d.wallpaper.handle); memset(&d.wallpaper, 0, sizeof(d.wallpaper)); }
        snprintf(d.wallpaper_path, sizeof(d.wallpaper_path), "%s", d.settings.wallpaper);
        if (d.wallpaper_path[0] && load_image(d.wallpaper_path, &d.wallpaper, 0) < 0) memset(&d.wallpaper, 0, sizeof(d.wallpaper));
    }
    if (d.cursor_dark != d.settings.cursor_dark || !d.cursors.handle) {
        if (d.cursors.handle) rl_destroy(d.cursors.handle);
        memset(&d.cursors, 0, sizeof(d.cursors));
        load_image(desk_cursor_path(&d.settings), &d.cursors, d.hot);
        d.cursor_dark = d.settings.cursor_dark;
    }
    relayout();
    d.dirty = 1;
}

static void save_settings(void) {
    desk_settings_save(&d.settings);
    apply_settings();
}

static void open_menu_page(int page, float x, float y) {
    desk_menu *m = &d.menu;
    desk_style st = menu_style();
    desk_menu_clear(m);
    if (page == M_PAGE_WIDGETS) {
        snprintf(m->title, sizeof(m->title), "widgets on empty workspaces");
        static const struct { const char *label; unsigned bit; uint32_t icon; } items[] = {
            { "Clock and date", DESK_W_CLOCK, ICON_INFO }, { "System readout", DESK_W_STATS, ICON_MEMORY },
            { "Shortcut legend", DESK_W_KEYS, ICON_APPS }, { "Running wolf", DESK_W_HERO, ICON_GAMES },
            { "Counters in the bar", DESK_W_BAR_STATS, ICON_SPEED },
        };
        for (unsigned i = 0; i < 5; ++i) {
            desk_item *it = desk_menu_add(m, M_WIDGET + (int)__builtin_ctz(items[i].bit), items[i].label, 0, 0);
            it->checked = (d.settings.widgets & items[i].bit) != 0;
        }
    } else if (page == M_PAGE_WALL) {
        snprintf(m->title, sizeof(m->title), "wallpaper");
        desk_menu_add(m, M_WALL_NONE, "Lupine grid", 0, 0)->checked = !d.settings.wallpaper[0];
        scan_wallpapers();
        for (int i = 0; i < wall_count; ++i) {
            char label[48];
            snprintf(label, sizeof(label), "%.*s", (int)strlen(walls[i]) - 9, walls[i] + 5);
            if (label[0] >= 'a' && label[0] <= 'z') label[0] = (char)(label[0] - 32);
            char path[96];
            snprintf(path, sizeof(path), "/system/assets/%s", walls[i]);
            desk_menu_add(m, M_WALL + i, label, 0, 0)->checked = !strcmp(path, d.settings.wallpaper);
        }
    } else if (page == M_PAGE_RICE) {
        snprintf(m->title, sizeof(m->title), "rice (desktop)");
        static const char *labels[] = { "Lupine", "Harbor", "Windows" };
        for (int i = 0; i < 3; ++i) desk_menu_add(m, M_RICE + i, labels[i], ICON_PALETTE, 0)->checked = i == 0;
    } else if (page == M_OFF) {
        snprintf(m->title, sizeof(m->title), "%s", desk_user());
        desk_menu_add(m, M_LOCK, "Lock", ICON_LOCK, "super+l");
        desk_menu_add(m, M_SETTINGS, "Settings", ICON_SETTINGS, 0);
        desk_menu_add(m, M_REBOOT, "Restart", ICON_REFRESH, 0)->separator = 1;
        desk_menu_add(m, M_OFF, "Shut down", ICON_POWER, 0);
    } else {
        int t = app_by_command("terminal"), f = app_by_command("files");
        if (t >= 0) desk_menu_add(m, M_APP + t, "Terminal", ICON_TERMINAL, "super+enter");
        if (f >= 0) desk_menu_add(m, M_APP + f, "Files", ICON_FOLDER, 0);
        desk_menu_add(m, M_SETTINGS, "Settings", ICON_SETTINGS, 0);
        desk_menu_add(m, M_PAGE_WIDGETS, "Widgets\xe2\x80\xa6", ICON_GRID, 0)->separator = 1;
        desk_menu_add(m, M_PAGE_WALL, "Wallpaper\xe2\x80\xa6", ICON_IMAGE, 0);
        desk_menu_add(m, M_CURSOR, d.settings.cursor_dark ? "Light cursor" : "Dark cursor", ICON_BRUSH, 0);
        desk_menu_add(m, M_PAGE_RICE, "Rice\xe2\x80\xa6", ICON_PALETTE, 0);
        desk_menu_add(m, M_LOCK, "Lock", ICON_LOCK, "super+l")->separator = 1;
        desk_menu_add(m, M_OFF, "Shut down\xe2\x80\xa6", ICON_POWER, 0);
    }
    desk_menu_show(m, x, y, (float)d.width, (float)d.height, &st);
}

static void open_window_menu(int index, float x, float y) {
    desk_menu *m = &d.menu;
    desk_style st = menu_style();
    managed *w = &d.windows[index];
    desk_menu_clear(m);
    snprintf(m->title, sizeof(m->title), "%s", w->title[0] ? w->title : "window");
    d.menu_window = index;
    desk_menu_add(m, M_W_ZOOM, w->maximized ? "Restore" : "Zoom", ICON_MAXIMIZE, "super+f");
    desk_menu_add(m, M_W_FLOAT, d.tiling ? "Float all windows" : "Tile all windows", ICON_GRID, "super+t");
    for (int k = 0; k < ws_count() && k < MAX_WS; ++k) {
        char label[40], hint[16];
        snprintf(label, sizeof(label), "Move to workspace %d", k + 1);
        snprintf(hint, sizeof(hint), "super+shift+%d", k + 1);
        desk_item *it = desk_menu_add(m, M_W_WS + k, label, ICON_DESKTOP, hint);
        it->enabled = k != w->ws;
        if (k == 0) it->separator = 1;
    }
    desk_menu_add(m, M_W_CLOSE, "Close", ICON_CLOSE, "super+q")->separator = 1;
    desk_menu_show(m, x, y, (float)d.width, (float)d.height, &st);
}

static void menu_choose(int id) {
    float mx = d.menu.x, my = d.menu.y;
    if (id >= M_APP && id < M_APP + DESK_MAX_APPS) { launch(id - M_APP); return; }
    if (id >= M_WIDGET && id < M_WIDGET + 16) {
        d.settings.widgets ^= 1u << (id - M_WIDGET);
        save_settings();
        open_menu_page(M_PAGE_WIDGETS, mx, my);     /* stay open: toggle several */
        return;
    }
    if (id == M_WALL_NONE || (id >= M_WALL && id < M_WALL + 16)) {
        if (id == M_WALL_NONE) d.settings.wallpaper[0] = 0;
        else snprintf(d.settings.wallpaper, sizeof(d.settings.wallpaper), "/system/assets/%s", walls[id - M_WALL]);
        save_settings();
        open_menu_page(M_PAGE_WALL, mx, my);
        return;
    }
    if (id >= M_RICE && id < M_RICE + 3) {
        if (id != M_RICE) { write_rice(rice_names[id - M_RICE]); toast("rice", "switching desktop..."); }
        return;
    }
    if (id >= M_W_WS && id < M_W_WS + MAX_WS) {
        if (d.menu_window >= 0 && d.windows[d.menu_window].used) { focus(d.menu_window); send_to_workspace(id - M_W_WS); }
        return;
    }
    switch (id) {
    case M_PAGE_WIDGETS: case M_PAGE_WALL: case M_PAGE_RICE: open_menu_page(id, mx, my); break;
    case M_CURSOR: d.settings.cursor_dark = !d.settings.cursor_dark; save_settings(); break;
    case M_SETTINGS: { int i = app_by_command("settings"); if (i >= 0) launch(i); break; }
    case M_LOCK: d.lock.locked = 1; break;
    case M_REBOOT: case M_OFF: {
        char why[160];
        if (desk_power(id == M_OFF ? DESK_POWER_OFF : DESK_POWER_REBOOT, why, sizeof(why)) < 0) toast("power", why);
        break;
    }
    case M_W_CLOSE: if (d.menu_window >= 0 && d.windows[d.menu_window].used) close_window(&d.windows[d.menu_window]); break;
    case M_W_ZOOM: if (d.menu_window >= 0 && d.windows[d.menu_window].used) toggle_zoom(&d.windows[d.menu_window]); break;
    case M_W_FLOAT: d.tiling = !d.tiling; relayout(); break;
    }
}

/* ---- drawing ---------------------------------------------------------------- */
static void draw_cursor(void) {
    int shape = CURSOR_ARROW;
    if (d.drag_kind >= HIT_N) {
        int k = d.drag_kind;
        shape = (k == HIT_E || k == HIT_W) ? CURSOR_WE : (k == HIT_N || k == HIT_S) ? CURSOR_NS
              : (k == HIT_NW || k == HIT_SE) ? CURSOR_NWSE : CURSOR_NESW;
    } else if (!d.drag_kind && !d.palette_open) {
        int hit;
        int index = window_at(d.mouse_x, d.mouse_y, &hit);
        if (index >= 0) {
            if (hit == HIT_E || hit == HIT_W) shape = CURSOR_WE;
            else if (hit == HIT_N || hit == HIT_S) shape = CURSOR_NS;
            else if (hit == HIT_NW || hit == HIT_SE) shape = CURSOR_NWSE;
            else if (hit == HIT_NE || hit == HIT_SW) shape = CURSOR_NESW;
        }
    }
    if (!d.cursors.handle) { ui_circle(&d.g, (float)d.mouse_x, (float)d.mouse_y, 5, 0xffffffff); return; }
    float hx = d.hot[shape][0], hy = d.hot[shape][1];
    ui_image(&d.g, d.cursors.handle, (float)d.cursors.width, (float)d.cursors.height,
             (ui_rect){ shape * 32.0f, 0, 32, 32 },
             (ui_rect){ d.mouse_x - hx, d.mouse_y - hy, 32, 32 }, 0xffffffff);
}

static int workspace_has_windows(int ws) {
    for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used && d.windows[i].ws == ws) return 1;
    return 0;
}

static int ws_cell_x(int i) { return 92 + i * 30; }

static uint32_t lerp_rgb(uint32_t a, uint32_t b, float t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    uint32_t r = 0xff000000u;
    for (int s = 0; s < 24; s += 8) {
        float ca = (float)((a >> s) & 0xff), cb = (float)((b >> s) & 0xff);
        r |= (uint32_t)(ca + (cb - ca) * t) << s;
    }
    return r;
}

/* Key legends: "super+enter" becomes small key caps. Returns the width. */
static float keycaps(ui_gfx *g, float x, float y, const char *keys, uint32_t ink, int draw) {
    float cx = x;
    const char *p = keys;
    while (*p) {
        const char *e = strchr(p, '+');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char tok[24];
        if (n >= sizeof(tok)) n = sizeof(tok) - 1;
        memcpy(tok, p, n);
        tok[n] = 0;
        float tw = ui_text_width(f_small, tok), bw = tw + 14;
        if (draw) {
            ui_fill(g, cx, y, bw, 19, C_LINE2);
            ui_fill(g, cx + 1, y + 1, bw - 2, 16, 0xff181c21);     /* 1px heavier bottom lip */
            ui_text_box(g, f_small, (ui_rect){ cx, y, bw, 17 }, 1, ink, tok);
        }
        cx += bw + 4;
        p = e ? e + 1 : p + n;
    }
    return cx - x - 4;
}

static void draw_background(uint64_t now) {
    ui_gfx *g = &d.g;
    int W = (int)d.width, H = (int)d.height;
    unsigned widgets = d.settings.widgets;
    if (d.wallpaper.handle) {
        ui_image(g, d.wallpaper.handle, (float)d.wallpaper.width, (float)d.wallpaper.height,
                 (ui_rect){ 0, 0, (float)d.wallpaper.width, (float)d.wallpaper.height },
                 (ui_rect){ 0, BAR_H, (float)W, (float)(H - BAR_H) }, 0xffffffff);
        ui_gradient(g, 0, BAR_H, (float)W, 90, 0x40000000, 0x00000000);
        goto readout;
    }
    /* Dot grid that breathes toward the centre, with a registration cross
     * every fourth intersection. Kept quiet: it is texture, not content. */
    float cx = W * 0.5f, cy = BAR_H + (H - BAR_H) * 0.5f, reach = W * 0.62f;
    int ix = 0;
    for (int x = 24; x < W; x += 48, ++ix) {
        int iy = 0;
        for (int y = BAR_H + 24; y < H; y += 48, ++iy) {
            float dx = x - cx, dy = (y - cy) * 1.3f;
            float k = 1.0f - sqrtf(dx * dx + dy * dy) / reach;
            if (k < 0) k = 0;
            uint32_t c = lerp_rgb(0xff121519, 0xff1e2329, k);
            if ((ix & 3) == 0 && (iy & 3) == 0) {
                ui_fill(g, (float)x - 4, (float)y, 9, 1, c);
                ui_fill(g, (float)x, (float)y - 4, 1, 9, c);
            } else {
                ui_fill(g, (float)x, (float)y, 2, 2, c);
            }
        }
    }
    /* Vignette: top and bottom bands fall off to black. */
    ui_gradient(g, 0, BAR_H, (float)W, 90, 0x58000000, 0x00000000);
    ui_gradient(g, 0, (float)H - 140, (float)W, 140, 0x00000000, 0x70000000);
readout:;
    int any = 0;
    for (int i = 0; i < MAX_WINDOWS; ++i) if (visible(&d.windows[i])) any = 1;
    if (any) return;

    /* Empty workspace: a halftone wolf in full gallop above a three-column
     * readout (time, machine, keys). Everything hangs off one column grid. */
    float bw = fminf(1120.0f, (float)W - 160.0f);
    float x0 = floorf((W - bw) * 0.5f);
    const float row = 26.0f, info_h = 4 * row + 6;
    float avail = (float)(H - BAR_H) - 120.0f;
    float pitch = 0, wolf_w = 0, wolf_h = 0;
    if (d.wolf && (widgets & DESK_W_HERO)) {
        pitch = bw * 0.94f / d.wolf_cols;
        if (pitch * d.wolf_rows + 40 + info_h > avail) pitch = (avail - 40 - info_h) / d.wolf_rows;
        if (pitch < 3) pitch = 0;
        wolf_w = pitch * d.wolf_cols;
        wolf_h = pitch * d.wolf_rows;
    }
    float block = wolf_h + (pitch ? 40 : 0) + info_h;
    float y0 = floorf(BAR_H + ((H - BAR_H) - block) * 0.46f);
    if (pitch) {
        int frame = (int)((now / 85000) % (uint64_t)d.wolf_count);
        const uint8_t *cells = d.wolf + (size_t)frame * d.wolf_cols * d.wolf_rows;
        float wx = floorf((W - wolf_w) * 0.5f);
        for (int r = 0; r < d.wolf_rows; ++r) {
            for (int c = 0; c < d.wolf_cols; ++c) {
                uint8_t v = cells[r * d.wolf_cols + c];
                if (!v) continue;
                float t = v / 255.0f;
                float rad = pitch * 0.5f * (0.24f + 0.62f * sqrtf(t));
                uint32_t col = lerp_rgb(0xff272c33, 0xff9c958a, t);
                if (t > 0.84f) col = lerp_rgb(0xff9c958a, C_AMBER, (t - 0.84f) / 0.16f);   /* rim light */
                ui_circle(g, wx + (c + 0.5f) * pitch, y0 + (r + 0.5f) * pitch, rad, col);
            }
        }
        d.dirty = 1;      /* animate */
        y0 += wolf_h + 16;
        ui_fill(g, x0, y0, bw, 1, C_LINE);
        y0 += 24;
    }
    if (!(widgets & (DESK_W_CLOCK | DESK_W_STATS | DESK_W_KEYS))) return;
    if (!pitch) y0 = floorf(H - info_h - 96);         /* no hero: the readout sits low, like a caption */
    /* Panel behind the readout keeps it legible on any wallpaper. */
    if (d.wallpaper.handle) {
        ui_shadow(g, x0 - 28, y0 - 30, bw + 56, info_h + 52, 0, 30, 0x60000000);
        ui_fill(g, x0 - 28, y0 - 30, bw + 56, info_h + 52, 0xc80f1216);
    }
    /* Column 1: time and date. */
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char hm[16], date[48], line[64];
    strftime(hm, sizeof(hm), "%H:%M", tm);
    strftime(date, sizeof(date), "%A, %d %B", tm);
    if (widgets & DESK_W_CLOCK) {
        ui_text(g, f_clock, x0, y0 - 6, C_TEXT, hm);
        ui_text(g, f_ui, x0 + 2, y0 + 56, C_DIM, date);
    }
    /* Column 2: the machine, live. */
    float c2 = x0 + floorf(bw * 0.34f);
    uint64_t used_mb = (d.sys.memory_total - d.sys.memory_free) >> 20, up = d.sys.uptime_us / 1000000;
    static const char *labels[] = { "cpu", "memory", "renderer", "uptime" };
    for (int i = 0; i < 4 && (widgets & DESK_W_STATS); ++i) {
        if (i == 0) snprintf(line, sizeof(line), "%u logical", d.sys.cpus);
        else if (i == 1) snprintf(line, sizeof(line), "%llu / %llu MiB", (unsigned long long)used_mb,
                                  (unsigned long long)(d.sys.memory_total >> 20));
        else if (i == 2) snprintf(line, sizeof(line), "%s", d.backend == RL_BACKEND_GPU ? "rayleigh, host gpu" : "rayleigh, cpu");
        else snprintf(line, sizeof(line), "%lluh %02llum %02llus", (unsigned long long)(up / 3600),
                      (unsigned long long)(up / 60 % 60), (unsigned long long)(up % 60));
        float ry = y0 + i * row;
        ui_text_box(g, f_small, (ui_rect){ c2, ry, 84, 20 }, 0, C_FAINT, labels[i]);
        ui_text_box(g, f_ui, (ui_rect){ c2 + 88, ry, bw * 0.3f, 20 }, 0, C_TEXT, line);
    }
    /* Column 3: the keys that matter. */
    float c3 = x0 + floorf(bw * 0.68f);
    static const char *keys[] = { "super", "super+enter", "super+1..9", "super+t" };
    static const char *acts[] = { "launcher", "terminal", "workspace", "tile / float" };
    for (int i = 0; i < 4 && (widgets & DESK_W_KEYS); ++i) {
        float ry = y0 + i * row;
        keycaps(g, c3, ry + 1, keys[i], C_TEXT, 1);
        ui_text_box(g, f_small, (ui_rect){ c3 + 168, ry, bw - (c3 - x0) - 168, 20 }, 0, C_DIM, acts[i]);
    }
}

static void draw_ghosts(uint64_t now, int layer) {
    ui_gfx *g = &d.g;
    for (int i = 0; i < MAX_GHOSTS; ++i) {
        ghost *gh = &d.ghosts[i];
        if (!gh->at || gh->float_layer != layer) continue;
        float t = (now - gh->at) / 180000.0f;
        if (t >= 1) { gh->at = 0; continue; }
        d.dirty = 1;
        float k = t * t;
        float inset = k * 10;
        uint32_t a = (uint32_t)((1 - t) * 255);
        ui_fill(g, gh->x + inset, gh->y + inset * 0.6f, gh->w - inset * 2, gh->h - inset * 1.2f, fade(0xff2a2f36, a));
        ui_fill(g, gh->x + inset + 1, gh->y + inset * 0.6f + 1, gh->w - inset * 2 - 2, gh->h - inset * 1.2f - 2,
                fade(0xff12161a, a));
    }
}

static void draw_windows(uint64_t now) {
    ui_gfx *g = &d.g;
    for (int pass = 0; pass < 2; ++pass) {
    draw_ghosts(now, pass);
    for (int k = 0; k < d.count; ++k) {
        int index = d.order[k];
        managed *w = &d.windows[index];
        if (!visible(w) || is_float_layer(w) != pass) continue;
        int active = index == d.focused;
        int fx, fy, fw, fh;
        frame_rect(w, &fx, &fy, &fw, &fh);
        float t = (now - w->opened_us) / 220000.0f;
        if (t > 1) t = 1;
        float ease = 1 - (1 - t) * (1 - t) * (1 - t) * (1 - t);
        if (t < 1) d.dirty = 1;
        uint32_t a8 = (uint32_t)((0.3f + 0.7f * ease) * 255);
        float lift = (1 - ease) * 8;
        fy += (int)lift;
        int cy = w->y + (int)lift;
        if (decorated(w)) {
            /* Depth: floating windows cast a soft shadow, the focused one glows. */
            if (!w->maximized && (pass == 1 || !d.tiling))
                ui_shadow(g, (float)fx, (float)fy + 8, (float)fw, (float)fh, 0, 22, fade(0xb0000000, a8));
            if (active && !w->maximized)
                ui_shadow(g, (float)fx, (float)fy, (float)fw, (float)fh, 0, 12, fade(0x30d8a658, a8));
            ui_fill(g, fx, fy, fw, fh, fade(active ? C_EDGE_A : C_LINE, a8));
            if (active) {
                ui_gradient(g, fx + BORDER, fy + BORDER, fw - BORDER * 2, TITLE_H, fade(0xff20262c, a8), fade(0xff171b20, a8));
                ui_fill(g, fx + BORDER, fy + BORDER, fw - BORDER * 2, 1, fade(0x14ffffff, a8));   /* inner highlight */
                ui_fill(g, fx + BORDER, fy + BORDER, 3, TITLE_H, fade(C_AMBER, a8));              /* indicator bar */
            } else {
                ui_fill(g, fx + BORDER, fy + BORDER, fw - BORDER * 2, TITLE_H, fade(C_BAR, a8));
            }
            ui_fill(g, fx + BORDER, fy + BORDER + TITLE_H - 1, fw - BORDER * 2, 1, fade(active ? 0xff2d333b : 0xff1c2025, a8));
            /* Title: "command" in bold, object handle dimmed. */
            const char *command = w->app >= 0 ? apps[w->app].command : "app";
            char meta[64];
            snprintf(meta, sizeof(meta), "   win %u  pid %llu", (unsigned)w->id, (unsigned long long)w->owner);
            float tx = fx + BORDER + 14;
            tx += ui_text(g, f_bold, tx, fy + BORDER + (TITLE_H - f_bold->ascent - f_bold->descent) / 2.0f,
                          fade(active ? C_TEXT : C_DIM, a8), command);
            ui_text(g, f_small, tx, fy + BORDER + (TITLE_H - f_small->ascent - f_small->descent) / 2.0f,
                    fade(C_FAINT, a8), meta);
            int hover_hit = HIT_NONE;
            if (window_at(d.mouse_x, d.mouse_y, &hover_hit) != index) hover_hit = HIT_NONE;
            float right = (float)(fx + fw - BORDER);
            ui_rect close_r = { right - CAPTION_W, fy + BORDER, CAPTION_W, TITLE_H - 1 };
            ui_rect max_r = { right - CAPTION_W * 2, fy + BORDER, CAPTION_W, TITLE_H - 1 };
            if (hover_hit == HIT_CLOSE) ui_fill(g, close_r.x, close_r.y, close_r.w, close_r.h, fade(C_RED, a8));
            if (hover_hit == HIT_MAX) ui_fill(g, max_r.x, max_r.y, max_r.w, max_r.h, fade(C_LINE2, a8));
            uint32_t glyph = active ? C_DIM : C_FAINT;
            ui_icon(g, i14, ICON_CLOSE, close_r, hover_hit == HIT_CLOSE ? 0xff0b0d10 : fade(glyph, a8));
            if (resizable(w)) ui_icon(g, i14, w->maximized ? ICON_RESTORE : ICON_MAXIMIZE, max_r,
                                      fade(hover_hit == HIT_MAX ? C_TEXT : glyph, a8));
        }
        ui_fill(g, w->x, cy, w->w, w->h, fade(0xff14171a, a8));
        if (w->image && w->content_w && w->content_h) {
            uint32_t cw = w->content_w < (uint32_t)w->w ? w->content_w : (uint32_t)w->w;
            uint32_t ch = w->content_h < (uint32_t)w->h ? w->content_h : (uint32_t)w->h;
            float iw = (float)(w->image_w ? w->image_w : cw), ih = (float)(w->image_h ? w->image_h : ch);
            ui_image(g, w->image, iw, ih, (ui_rect){ 0, 0, (float)cw, (float)ch },
                     (ui_rect){ (float)w->x, (float)cy, (float)cw, (float)ch }, fade(0xffffffff, a8));
        }
    }
    }
}

/* Status-line item laid out right to left. Returns the new right edge. */
static float bar_text_left(ui_gfx *g, float right, ui_font *f, uint32_t c, const char *s) {
    float w = ui_text_width(f, s);
    ui_text_box(g, f, (ui_rect){ right - w, 0, w + 1, BAR_H - 1 }, 0, c, s);
    return right - w;
}

static void draw_bar(uint64_t now) {
    ui_gfx *g = &d.g;
    float W = (float)d.width;
    const float cy = 4, ch = BAR_H - 9;          /* chip band: 4px top, 5px bottom (hairline) */
    (void)now;
    ui_fill(g, 0, 0, W, BAR_H - 1, C_BAR);
    ui_fill(g, 0, BAR_H - 1, W, 1, C_LINE);
    /* Hover target under the pointer. */
    d.hover_bar = 0;
    if (d.mouse_y < BAR_H && !d.palette_open) {
        if (d.mouse_x < 84) d.hover_bar = 1;
        for (int i = 0; i < ws_count(); ++i)
            if (d.mouse_x >= ws_cell_x(i) && d.mouse_x < ws_cell_x(i) + 26) d.hover_bar = 2 + i;
        if (d.mouse_x >= ws_cell_x(ws_count()) && d.mouse_x < ws_cell_x(ws_count()) + 76) d.hover_bar = 20;
        if (d.power_x > 0 && d.mouse_x >= d.power_x) d.hover_bar = 21;
    }
    /* Wordmark opens the palette. */
    if (d.hover_bar == 1 || d.palette_open) ui_fill(g, 0, 0, 84, BAR_H - 1, C_HOVER);
    ui_fill(g, 14, BAR_H * 0.5f - 4.5f, 8, 8, C_AMBER);
    ui_fill(g, 16, BAR_H * 0.5f - 2.5f, 4, 4, C_BAR);
    ui_text_box(g, f_bold, (ui_rect){ 30, 0, 54, BAR_H - 1 }, 0, d.hover_bar == 1 ? 0xfff0c27a : C_AMBER, "emuru");
    ui_fill(g, 84, 9, 1, BAR_H - 19, C_LINE);
    /* Workspaces: current is a filled amber cell, occupied ones carry a tick. */
    for (int i = 0; i < ws_count(); ++i) {
        float x = (float)ws_cell_x(i);
        int cur = i == d.ws, used = workspace_has_windows(i), hov = d.hover_bar == 2 + i;
        if (cur) ui_fill(g, x, cy, 26, ch, C_AMBER);
        else if (hov) ui_fill(g, x, cy, 26, ch, C_HOVER);
        char label[2] = { (char)('1' + i), 0 };
        ui_text_box(g, f_bold, (ui_rect){ x, cy, 26, ch - 1 }, 1,
                    cur ? 0xff14161a : (hov || used ? C_TEXT : C_FAINT), label);
        if (used) ui_fill(g, x + 10, cy + ch - 4, 6, 2, cur ? 0xff5c4214 : C_AMBER);
    }
    /* Layout mode. */
    float mode_x = (float)ws_cell_x(ws_count());
    ui_fill(g, mode_x - 4, 9, 1, BAR_H - 19, C_LINE);
    if (d.hover_bar == 20) ui_fill(g, mode_x + 2, cy, 70, ch, C_HOVER);
    ui_icon(g, i14, d.tiling ? ICON_GRID : ICON_DESKTOP, (ui_rect){ mode_x + 4, cy, 22, ch }, d.tiling ? C_AMBER : C_DIM);
    ui_text_box(g, f_small, (ui_rect){ mode_x + 28, cy, 44, ch }, 0, C_DIM, d.tiling ? "tile" : "float");
    /* Focused object as an address. */
    char mid[160] = "";
    if (d.focused >= 0 && d.windows[d.focused].used) {
        managed *w = &d.windows[d.focused];
        snprintf(mid, sizeof(mid), "%s/win/%u", w->app >= 0 ? apps[w->app].command : "app", (unsigned)w->id);
    } else {
        snprintf(mid, sizeof(mid), "desktop/ws/%d", d.ws + 1);
    }
    float pw = ui_text_width(f_ui, "emuru://"), mw = ui_text_width(f_ui, mid);
    float mx = floorf((W - pw - mw) / 2);
    ui_text_box(g, f_ui, (ui_rect){ mx, 0, pw + 1, BAR_H - 1 }, 0, C_FAINT, "emuru://");
    ui_text_box(g, f_ui, (ui_rect){ mx + pw, 0, mw + 1, BAR_H - 1 }, 0, d.focused >= 0 ? C_TEXT : C_DIM, mid);
    /* Right: session/power chip and the clock. Live counters are the
     * optional "bar-stats" widget (off by default). */
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char clock[24], day[24], s[48];
    strftime(clock, sizeof(clock), "%H:%M", tm);
    strftime(day, sizeof(day), "%a %d", tm);
    float r = W - 12;
    const char *who = desk_user();
    float chip_w = 40 + ui_text_width(f_small, who);
    d.power_x = r - chip_w;
    int hot = d.hover_bar == 21 || (d.menu.open && d.menu.title[0] == 'p');
    ui_fill(g, r - chip_w, cy, chip_w, ch, hot ? C_LINE2 : C_LINE);
    ui_fill(g, r - chip_w + 1, cy + 1, chip_w - 2, ch - 2, hot ? C_HOVER : 0xff13171b);
    ui_icon(g, i14, ICON_POWER, (ui_rect){ r - chip_w + 4, cy, 20, ch }, C_AMBER);
    ui_text_box(g, f_small, (ui_rect){ r - chip_w + 26, cy, chip_w - 30, ch }, 0, C_DIM, who);
    r -= chip_w + 16;
    r = bar_text_left(g, r, f_bold, C_TEXT, clock) - 8;
    r = bar_text_left(g, r, f_ui, C_DIM, day) - 14;
    if (!(d.settings.widgets & DESK_W_BAR_STATS)) return;
    ui_fill(g, r, 9, 1, BAR_H - 19, C_LINE);
    r -= 14;
    snprintf(s, sizeof(s), "%u", d.sys.processes);
    r = bar_text_left(g, r, f_ui, C_TEXT, s) - 6;
    r = bar_text_left(g, r, f_small, C_FAINT, "procs") - 18;
    uint64_t used_mb = (d.sys.memory_total - d.sys.memory_free) >> 20;
    snprintf(s, sizeof(s), "%lluM", (unsigned long long)used_mb);
    r = bar_text_left(g, r, f_ui, C_TEXT, s) - 6;
    bar_text_left(g, r, f_small, C_FAINT, "mem");
}

/* Visible window into the filtered palette list. */
#define PAL_ROWS 9
static int palette_view(int m) {
    if (d.palette_sel >= m) d.palette_sel = m ? m - 1 : 0;
    if (d.palette_sel < d.palette_top) d.palette_top = d.palette_sel;
    if (d.palette_sel >= d.palette_top + PAL_ROWS) d.palette_top = d.palette_sel - PAL_ROWS + 1;
    if (d.palette_top > m - PAL_ROWS) d.palette_top = m > PAL_ROWS ? m - PAL_ROWS : 0;
    if (d.palette_top < 0) d.palette_top = 0;
    return m > PAL_ROWS ? PAL_ROWS : m;
}

static void draw_palette(void) {
    if (!d.palette_open) return;
    ui_gfx *g = &d.g;
    float W = (float)d.width, H = (float)d.height;
    ui_fill(g, 0, BAR_H, W, H - BAR_H, 0xb0070809);
    float pw = 640, x = floorf((W - pw) / 2), y = floorf(H * 0.18f);
    entry all[48], shown[48];
    int n = palette_entries(all, 48);
    int m = palette_filter(all, n, shown);
    int rows = palette_view(m);
    float list_h = (m ? rows : 1) * 36;
    float ph = 54 + list_h + 8 + 28;
    ui_shadow(g, x, y + 10, pw, ph, 0, 34, 0xc0000000);
    ui_fill(g, x - 1, y - 1, pw + 2, ph + 2, C_LINE2);
    ui_fill(g, x, y, pw, ph, C_PANEL);
    ui_fill(g, x - 1, y - 1, pw + 2, 2, C_AMBER);
    ui_text_box(g, f_bold, (ui_rect){ x + 18, y, 24, 52 }, 0, C_AMBER, ">");
    if (d.query[0]) ui_text_box(g, f_big, (ui_rect){ x + 44, y, pw - 160, 52 }, 0, C_TEXT, d.query);
    else ui_text_box(g, f_big, (ui_rect){ x + 44, y, pw - 160, 52 }, 0, C_FAINT, "run an app or command");
    float cx = x + 44 + (d.query[0] ? ui_text_width(f_big, d.query) : 0) + 2;
    ui_fill(g, cx, y + 14, 2, 24, C_AMBER);
    char cnt[24];
    snprintf(cnt, sizeof(cnt), m ? "%d/%d" : "0", d.palette_sel + 1, m);
    ui_text_box(g, f_small, (ui_rect){ x + pw - 90, y, 76, 52 }, 2, C_FAINT, cnt);
    ui_fill(g, x, y + 52, pw, 1, C_LINE);
    for (int i = 0; i < rows; ++i) {
        int ei = d.palette_top + i;
        float ry = y + 54 + i * 36;
        int sel = ei == d.palette_sel;
        if (sel) {
            ui_fill(g, x + 1, ry, pw - 2, 36, 0xff1d2228);
            ui_fill(g, x + 1, ry, 3, 36, C_AMBER);
        }
        ui_icon(g, i16, shown[ei].icon, (ui_rect){ x + 14, ry, 32, 36 }, sel ? C_AMBER : C_DIM);
        /* Label with the matched fragment lit in amber. */
        uint32_t ink = sel ? C_TEXT : 0xffc4bfb4;
        float lx = x + 56, ty = ry + 18 - (f_ui->ascent + f_ui->descent) / 2.0f;
        const char *label = shown[ei].label;
        const char *hit = d.query[0] ? emuru_strcasestr(label, d.query) : 0;
        if (hit) {
            size_t pre = (size_t)(hit - label), len = strlen(d.query);
            lx += ui_text_n(g, f_ui, lx, ty, ink, label, pre);
            lx += ui_text_n(g, f_ui, lx, ty, C_AMBER, hit, len);
            ui_text(g, f_ui, lx, ty, ink, hit + len);
        } else {
            ui_text(g, f_ui, lx, ty, ink, label);
        }
        const char *hint = shown[ei].hint;
        if (!strncmp(hint, "super", 5)) {
            float kw = keycaps(g, 0, 0, hint, 0, 0);
            keycaps(g, x + pw - 16 - kw, ry + 9, hint, sel ? C_TEXT : C_DIM, 1);
        } else {
            ui_text_box(g, f_small, (ui_rect){ x + pw - 150, ry, 134, 36 }, 2, sel ? C_DIM : C_FAINT, hint);
        }
    }
    if (m == 0) {
        char none[96];
        snprintf(none, sizeof(none), "nothing matches \"%s\"", d.query);
        ui_text_box(g, f_ui, (ui_rect){ x + 18, y + 54, pw - 36, 36 }, 0, C_FAINT, none);
    }
    if (m > rows) {            /* scrollbar */
        float th = list_h * rows / m;
        float ty = y + 54 + (list_h - th) * d.palette_top / (float)(m - rows);
        ui_fill(g, x + pw - 5, y + 54, 3, list_h, 0xff1a1e23);
        ui_fill(g, x + pw - 5, ty, 3, th, C_LINE2);
    }
    float fy = y + ph - 28;
    ui_fill(g, x, fy, pw, 1, C_LINE);
    /* Footer legend as key caps. */
    static const char *fk[] = { "\xe2\x86\x91+\xe2\x86\x93", "enter", "esc" };
    static const char *fa[] = { "select", "run", "close" };
    float lx = x + 18;
    for (int i = 0; i < 3; ++i) {
        lx += keycaps(g, lx, fy + 4, fk[i], C_DIM, 1) + 8;
        ui_text_box(g, f_small, (ui_rect){ lx, fy + 1, 80, 24 }, 0, C_FAINT, fa[i]);
        lx += ui_text_width(f_small, fa[i]) + 24;
    }
}

static void draw_toast(uint64_t now) {
    if (now >= d.toast_until) return;
    ui_gfx *g = &d.g;
    float remaining = (d.toast_until - now) / 1000000.0f;
    float since = (now - d.toast_from) / 1000000.0f;
    float tin = since / 0.22f, tout = remaining / 0.35f;
    float t = fminf(1.0f, fminf(tin, tout));
    t = 1 - (1 - t) * (1 - t);
    float w = 380, h = 62;
    float x = d.width - w - 12 + (1 - t) * 28, y = BAR_H + 10;
    uint32_t a = (uint32_t)(t * 255);
    ui_shadow(g, x, y + 6, w, h, 0, 18, fade(0xa0000000, a));
    ui_fill(g, x - 1, y - 1, w + 2, h + 2, fade(C_LINE2, a));
    ui_fill(g, x, y, w, h, fade(C_PANEL, a));
    ui_fill(g, x, y, 3, h, fade(C_AMBER, a));
    ui_icon(g, i16, ICON_INFO, (ui_rect){ x + 10, y + 4, 34, h - 8 }, fade(C_AMBER, a));
    ui_text(g, f_bold, x + 52, y + 11, fade(C_TEXT, a), d.toast_title);
    ui_text(g, f_small, x + 52, y + 33, fade(C_DIM, a), d.toast_body);
    float life = (d.toast_until - now) / (float)(d.toast_until - d.toast_from);
    ui_fill(g, x + 3, y + h - 2, (w - 3) * life, 2, fade(0xff7a6030, a));
    d.dirty = 1;
}

static void render(void) {
    uint64_t now = emuru_time_us();
    ui_gfx *g = &d.g;
    ui_gfx_begin(g, d.display, d.width, d.height, 1, C_BG);
    draw_background(now);
    draw_windows(now);
    draw_bar(now);
    draw_palette();
    draw_toast(now);
    desk_style st = menu_style();
    desk_menu_draw(g, &d.menu, d.mouse_x, d.mouse_y, &st);
    if (d.lock.locked) {
        st.bg = 0xff0b0d10;
        desk_lock_draw(g, &d.lock, (float)d.width, (float)d.height, &st, f_clock, now);
        d.dirty = 1;
    }
    draw_cursor();
    ui_gfx_end(g);
    rl_display_present();
    d.frames++;
    if (now - d.fps_us >= 1000000) { d.fps = d.frames; d.frames = 0; d.fps_us = now; }
}

/* ---- input ---------------------------------------------------------------- */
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

static void open_palette(void) {
    d.palette_open = 1;
    d.palette_sel = 0;
    d.palette_top = 0;
    d.query[0] = 0;
    d.dirty = 1;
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
    if (d.palette_open) {
        float W = (float)d.width, H = (float)d.height;
        float pw = 640, x = floorf((W - pw) / 2), y = floorf(H * 0.18f);
        entry all[48], shown[48];
        int m = palette_filter(all, palette_entries(all, 48), shown);
        int rows = palette_view(m);
        if (d.mouse_x >= x && d.mouse_x < x + pw && d.mouse_y >= y + 54 && d.mouse_y < y + 54 + rows * 36) {
            run_entry(&shown[d.palette_top + (int)((d.mouse_y - (y + 54)) / 36)]);
            return;
        }
        d.palette_open = 0;
        d.dirty = 1;
        return;
    }
    if (d.mouse_y < BAR_H) {
        if (d.mouse_x < 84) { open_palette(); return; }
        if (d.power_x > 0 && d.mouse_x >= d.power_x) { open_menu_page(M_OFF, d.power_x, BAR_H + 4); return; }
        for (int i = 0; i < ws_count(); ++i)
            if (d.mouse_x >= ws_cell_x(i) && d.mouse_x < ws_cell_x(i) + 26) { switch_workspace(i); return; }
        if (d.mouse_x >= ws_cell_x(ws_count()) && d.mouse_x < ws_cell_x(ws_count()) + 76) {
            d.tiling = !d.tiling;
            relayout();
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
            if (d.last_click_target == index + 1000 && now - d.last_click_us < 450000 && resizable(w)) {
                toggle_zoom(w);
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
            else if (hit == HIT_MAX && resizable(w)) toggle_zoom(w);
        }
    }
    if (d.drag_kind == HIT_TITLE && d.drag_window >= 0 && d.tiling) {
        /* Drop on another tile: swap their positions in the stack. */
        managed *a = &d.windows[d.drag_window];
        int hit;
        int over = window_at(d.mouse_x, d.mouse_y, &hit);
        if (over >= 0 && over != d.drag_window && resizable(&d.windows[over])) {
            int s = a->seq; a->seq = d.windows[over].seq; d.windows[over].seq = s;
        }
        relayout();
    } else if (d.drag_kind == HIT_TITLE && d.drag_window >= 0) {
        remember_float(&d.windows[d.drag_window]);
    } else if (d.drag_kind >= HIT_N && d.drag_window >= 0) {
        remember_float(&d.windows[d.drag_window]);
    }
    d.drag_kind = 0;
    d.press_window = -1;
    d.press_hit = HIT_NONE;
    d.dirty = 1;
}

static void motion(void) {
    if (d.palette_open) {
        float W = (float)d.width, H = (float)d.height;
        float x = floorf((W - 640) / 2), y = floorf(H * 0.18f);
        entry all[48], shown[48];
        int m = palette_filter(all, palette_entries(all, 48), shown);
        int rows = palette_view(m);
        if (d.mouse_x >= x && d.mouse_x < x + 640 && d.mouse_y >= y + 54 && d.mouse_y < y + 54 + rows * 36)
            d.palette_sel = d.palette_top + (int)((d.mouse_y - (y + 54)) / 36);
        return;
    }
    if (d.drag_kind && d.drag_window >= 0) {
        managed *w = &d.windows[d.drag_window];
        int dx = d.mouse_x - d.drag_x, dy = d.mouse_y - d.drag_y;
        if (d.drag_kind == HIT_TITLE) {
            if (!d.tiling && !w->maximized) {
                w->x = d.drag_wx + dx;
                w->y = d.drag_wy + dy;
                if (w->y < BAR_H + TITLE_H + 1) w->y = BAR_H + TITLE_H + 1;
                if (w->y > (int)d.height - 8) w->y = (int)d.height - 8;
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
    if (index >= 0 && hit == HIT_CLIENT && !d.palette_open)
        post_pointer(&d.windows[index], EMURU_EVENT_MOTION, 0, 0);
}

static void cycle_focus(int step) {
    int cur = -1;
    for (int k = 0; k < d.count; ++k) if (d.order[k] == d.focused) cur = k;
    for (int tries = 0; tries < d.count; ++tries) {
        cur = (cur + step + d.count) % d.count;
        if (d.count && visible(&d.windows[d.order[cur]])) { focus(d.order[cur]); return; }
    }
}

static void key(const emuru_input_event *e) {
    int pressed = e->value != 0;
    uint32_t code = e->code;
    int super = (e->modifiers & EMURU_MOD_META) != 0;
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
            if (d.meta_down && !d.meta_used) { if (d.palette_open) d.palette_open = 0; else open_palette(); }
            d.meta_down = 0;
        }
        d.dirty = 1;
        return;
    }
    if (pressed && d.palette_open) {
        size_t len = strlen(d.query);
        entry all[48], shown[48];
        int m = palette_filter(all, palette_entries(all, 48), shown);
        if (code == EMURU_KEY_ESC) d.palette_open = 0;
        else if (code == EMURU_KEY_BACKSPACE && len) { d.query[len - 1] = 0; d.palette_sel = 0; }
        else if (code == EMURU_KEY_DOWN || code == EMURU_KEY_TAB) { if (m) d.palette_sel = (d.palette_sel + 1) % m; }
        else if (code == EMURU_KEY_UP) { if (m) d.palette_sel = (d.palette_sel + m - 1) % m; }
        else if (code == EMURU_KEY_ENTER || code == EMURU_KEY_KPENTER) { if (m) run_entry(&shown[d.palette_sel]); }
        else {
            uint32_t text = emuru_key_text(code, e->modifiers);
            if (text >= 32 && text < 127 && len + 1 < sizeof(d.query)) { d.query[len] = (char)text; d.query[len + 1] = 0; d.palette_sel = 0; }
        }
        d.dirty = 1;
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_ALT) && code == EMURU_KEY_F4) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        if (d.focused >= 0) close_window(&d.windows[d.focused]);
        return;
    }
    if (pressed && super) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        d.meta_used = 1;
        int shift = (e->modifiers & EMURU_MOD_SHIFT) != 0;
        if (code == 38) {                                   /* L */
            d.lock.locked = 1;
        } else if (code >= 2 && code <= 10) {               /* 1..9 */
            if (shift) send_to_workspace((int)code - 2); else switch_workspace((int)code - 2);
        } else if (code == EMURU_KEY_ENTER) {
            launch(1);
        } else if (code == 20) {                            /* T */
            d.tiling = !d.tiling;
            toast(d.tiling ? "tiling" : "floating", d.tiling ? "windows are arranged automatically" : "drag and resize freely");
            relayout();
        } else if (code == 33) {                            /* F */
            if (d.focused >= 0) toggle_zoom(&d.windows[d.focused]);
        } else if (code == 16) {                            /* Q */
            if (d.focused >= 0) close_window(&d.windows[d.focused]);
        } else if (code == 36 || code == EMURU_KEY_RIGHT || code == EMURU_KEY_DOWN) cycle_focus(1);   /* J */
        else if (code == 37 || code == EMURU_KEY_LEFT || code == EMURU_KEY_UP) cycle_focus(-1);      /* K */
        else if (code == 32) open_palette();                /* D */
        d.dirty = 1;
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
    if (d.palette_open) {
        entry all[48], shown[48];
        int m = palette_filter(all, palette_entries(all, 48), shown);
        d.palette_sel += delta > 0 ? -1 : 1;
        if (d.palette_sel < 0) d.palette_sel = 0;
        if (d.palette_sel >= m) d.palette_sel = m ? m - 1 : 0;
        return;
    }
    int hit;
    int index = window_at(d.mouse_x, d.mouse_y, &hit);
    if (index >= 0 && hit == HIT_CLIENT) post_pointer(&d.windows[index], EMURU_EVENT_WHEEL, 0, delta);
}

/* ----------------------------------------------------------------------------- */
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    memset(&d, 0, sizeof(d));
    d.focused = -1;
    d.capture = -1;
    d.press_window = -1;
    d.tiling = 1;
    rl_device_info info;
    if (rl_query(&info) || info.backend == RL_BACKEND_NONE) {
        printf("lupine: no Rayleigh device\n");
        return 1;
    }
    d.backend = (int)info.backend;
    int acquired = 0;
    for (int attempt = 0; attempt < 60 && !acquired; ++attempt) {
        if (!rl_display_acquire(&d.display, &d.width, &d.height) && !emuru_compositor_claim()) acquired = 1;
        else emuru_sleep_us(100000);
    }
    if (!acquired) { printf("lupine: display busy\n"); return 1; }
    ui_gfx_init(&d.g);
    ui_theme_remap(0);              /* the desktop uses literal colours */
    f_ui = ui_font_get("mono", 14);
    f_bold = ui_font_get("mono-bold", 14);
    f_small = ui_font_get("mono", 12);
    f_big = ui_font_get("mono", 22);
    f_clock = ui_font_get("mono-bold", 52);
    i14 = ui_font_get("icons", 14);
    i16 = ui_font_get("icons", 18);
    i20 = ui_font_get("icons", 20);
    (void)i20;
    app_count = desk_apps_load(apps, DESK_MAX_APPS);
    desk_settings_load(&d.settings, LUPINE_WIDGETS);
    d.cursor_dark = -1;
    apply_settings();
    load_wolf();
    d.mouse_x = (int)d.width / 2;
    d.mouse_y = (int)d.height / 2;
    emuru_system_query(&d.sys);
    printf("EMURU: desktop online %ux%u backend=%u rice=lupine\n", d.width, d.height, info.backend);
    toast("lupine", "super opens the launcher");
    d.dirty = 1;
    uint64_t last_reap = 0, last_clock = 0, last_paint = 0;
    for (;;) {
        emuru_input_event events[64];
        uint64_t timeout = d.dirty ? 4000 : 50000;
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
                    else if (e->value && d.mouse_y >= BAR_H && !d.palette_open)
                        open_menu_page(0, (float)d.mouse_x, (float)d.mouse_y);
                    else if (e->value && d.mouse_y < BAR_H)
                        open_menu_page(M_OFF, (float)d.mouse_x, BAR_H + 4);
                }
                break;
            case EMURU_INPUT_WHEEL: wheel(e->value); break;
            case EMURU_INPUT_KEY: key(e); break;
            }
            d.dirty = 1;
        }
        sync_windows();
        sync_visibility();
        uint64_t now = emuru_time_us();
        if (now - last_reap > 500000) { reap_children(); last_reap = now; }
        if (desk_settings_poll(&d.settings, LUPINE_WIDGETS, now)) apply_settings();
        if (now - last_clock > 1000000) {
            last_clock = now;
            emuru_system_query(&d.sys);
            d.dirty = 1;
        }
        if (d.dirty && now - last_paint >= 8000) {
            last_paint = now;
            d.dirty = 0;
            render();
        }
    }
}
