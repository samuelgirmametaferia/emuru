/* Emuru Desktop — compositor, window manager and shell (taskbar, Start).
 *
 * The desktop owns the display. Every frame it composites wallpaper, desktop
 * icons, application windows (their GPU content images, sampled directly),
 * window chrome, the taskbar, Start and the cursor in one Rayleigh command
 * buffer. Applications never touch the screen: they render into their own
 * images and the kernel brokers input/resize/close messages.
 *
 * Apps declare their own name, icon and colour (/system/apps/NAME.app); every
 * icon here is drawn from that declaration in one tile style. Task View
 * (Win+Tab or the taskbar button) shows the open windows and the virtual
 * desktops; Win+Ctrl+Left/Right switch desktops, Win+L locks, right-click
 * the desktop for widgets, wallpaper and power.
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
#define TASKBAR_H 40
#define TITLE_H 31
#define BORDER 1
#define RESIZE_GRIP 6
#define CAPTION_W 46

enum { CURSOR_ARROW, CURSOR_IBEAM, CURSOR_WE, CURSOR_NS, CURSOR_NWSE, CURSOR_NESW, CURSOR_HAND, CURSOR_BUSY };
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_MIN, HIT_MAX, HIT_CLOSE,
       HIT_N, HIT_S, HIT_E, HIT_W, HIT_NE, HIT_NW, HIT_SE, HIT_SW };

/* Apps declare themselves in /system/apps/<name>.app (desk.h). */
static desk_app apps[DESK_MAX_APPS];
static int app_count;
#define APP_COUNT app_count
static const char *pinned_commands[] = { "files", "terminal", "edit", "harvard", "studio", "video" };
static const char *desktop_commands[] = { "harvard", "files", "terminal", "edit", "studio", "settings" };
static const char *tile_commands[] = { "harvard", "studio", "terminal", "edit", "files", "video", "calc", "tasks",
                                       "paint", "settings" };
#define PINNED_COUNT 6
#define DESKTOP_ICON_COUNT 6
static int pinned[PINNED_COUNT], desktop_icons[DESKTOP_ICON_COUNT], tile_apps[10];
#define MAX_DESKS 9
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
    uint64_t opened_us, closing_us;
    float anim;            /* 0..1 open/restore animation */
    int desk;              /* virtual desktop */
} managed;

static struct {
    rl_image display;
    uint32_t width, height;
    ui_gfx g;
    rl_image_info wallpaper, cursors;
    uint8_t hot[8][2];
    managed windows[MAX_WINDOWS];
    int order[MAX_WINDOWS];   /* z order, bottom first */
    int count;
    int focused;              /* index into windows, -1 none */
    int mouse_x, mouse_y, buttons;
    uint32_t modifiers;
    /* drag state */
    int drag_kind, drag_window, drag_x, drag_y;
    int drag_wx, drag_wy, drag_ww, drag_wh;
    int capture;              /* window receiving a client drag */
    int press_hit, press_window;
    /* shell state */
    int start_open;
    float start_anim;
    int start_hover;
    float start_scroll, start_scroll_max;   /* app list scroll offset (px) */
    char search[64];
    int search_focus;
    uint64_t last_click_us;
    int last_click_target;
    int selected_icon;
    uint64_t toast_until;
    char toast_title[64], toast_body[128];
    int dirty;
    uint64_t boot_us;
    int backend;
    int launched_pid_count;
    uint64_t launched[64];    /* pids of apps we started, with their app index */
    int launched_app[64], launched_gone[64];
    int tray_hover;
    int desk, desk_count;     /* virtual desktops */
    int taskview_open;
    desk_settings settings;
    desk_menu menu;
    desk_lock lock;
    rl_image_info bloom;
    char wallpaper_path[128];
    int cursor_dark, menu_window, menu_slot_app;
    float user_x;
    int capture_pending;      /* render the next frame into a screenshot */
    float clock_x0, clock_x1;   /* taskbar clock: opens Calendar */
} d;

static const desk_rice_info windows_info = { "windows", "Bloom (default)", DESK_W_BAR_STATS, 0 };
static int point_in(ui_rect r);
static int shown(const managed *w) { return w->used && !w->minimized && w->desk == d.desk; }

static ui_font *f_regular, *f_small, *f_semibold, *f_title, *f_clock;
static ui_font *i20, *i32, *i48, *i16;

/* ------------------------------------------------------------------------ */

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

static void toast(const char *title, const char *body) {
    emuru_strlcpy(d.toast_title, title, sizeof(d.toast_title));
    emuru_strlcpy(d.toast_body, body, sizeof(d.toast_body));
    d.toast_until = emuru_time_us() + 6000000;
    d.dirty = 1;
}

static void launch(int app) {
    if (app < 0 || app >= app_count) return;
    emuru_process process;
    long r = desk_launch(&apps[app], "", &process);
    emuru_log("desktop: launch %s -> %ld", apps[app].exec, r);
    if (r < 0) {
        char body[128];
        snprintf(body, sizeof(body), "%s could not start: %s.", apps[app].name,
                 r == EMURU_EPERM ? "not permitted" : "out of processes or memory");
        toast("App unavailable", body);
        return;
    }
    if (d.launched_pid_count < 64) {
        d.launched_app[d.launched_pid_count] = app;
        d.launched_gone[d.launched_pid_count] = 0;
        d.launched[d.launched_pid_count++] = process.pid;
    }
    emuru_object_close(process.output.token);
    if (process.control) emuru_object_close(process.control);
}

/* Reap children that have exited (they disappear from the process list), on
 * the poll after the one that first saw them gone. */
static void reap_children(void) {
    static emuru_process_info list[128];
    int n = emuru_system_processes(list, 128);
    if (n < 0 || n >= 128) return;
    for (int i = 0; i < d.launched_pid_count; ++i) {
        int alive = 0;
        for (int j = 0; j < n; ++j) if (list[j].pid == d.launched[i]) alive = 1;
        if (alive) { d.launched_gone[i] = 0; continue; }
        if (!d.launched_gone[i]++) continue;
        emuru_process_wait(d.launched[i]);
        emuru_process_reap(d.launched[i]);
        --d.launched_pid_count;
        d.launched[i] = d.launched[d.launched_pid_count];
        d.launched_app[i] = d.launched_app[d.launched_pid_count];
        d.launched_gone[i] = d.launched_gone[d.launched_pid_count];
        --i;
    }
}

/* Which app owns a window: the one we launched with that pid, otherwise
 * (started from a shell, say) the app whose program the owning process runs. */
static int app_for_owner(uint64_t owner) {
    for (int i = 0; i < d.launched_pid_count; ++i) if (d.launched[i] == owner) return d.launched_app[i];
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

/* ---- window bookkeeping --------------------------------------------------- */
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

static int work_height(void) { return (int)d.height - TASKBAR_H; }

static void configure(managed *w) {
    emuru_compositor_configure(w->id, (uint32_t)w->w, (uint32_t)w->h, 0);
}

static void sync_windows(void) {
    static emuru_window_info infos[MAX_WINDOWS];
    int n = emuru_compositor_list(infos, MAX_WINDOWS);
    if (n < 0) return;
    /* Removed windows */
    for (int i = 0; i < MAX_WINDOWS; ++i) {
        if (!d.windows[i].used) continue;
        int alive = 0;
        for (int j = 0; j < n; ++j) if (infos[j].window == d.windows[i].id) alive = 1;
        if (!alive) {
            d.windows[i].used = 0;
            int pos = -1;
            for (int k = 0; k < d.count; ++k) if (d.order[k] == i) pos = k;
            if (pos >= 0) { for (int k = pos; k < d.count - 1; ++k) d.order[k] = d.order[k + 1]; d.count--; }
            if (d.focused == i) {
                d.focused = -1;
                for (int k = d.count - 1; k >= 0; --k)
                    if (!d.windows[d.order[k]].minimized) { focus(d.order[k]); break; }
            }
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
            w->app = app_for_owner(w->owner);
            w->w = (int)infos[j].width;
            w->h = (int)infos[j].height;
            if (w->w > (int)d.width - 40) w->w = (int)d.width - 40;
            if (w->h > work_height() - TITLE_H - 20) w->h = work_height() - TITLE_H - 20;
            /* Cascade new windows from the centre. */
            int cascade = (d.count % 6) * 28;
            w->x = ((int)d.width - w->w) / 2 - 80 + cascade;
            w->y = (work_height() - w->h - TITLE_H) / 2 + TITLE_H - 40 + cascade;
            if (w->x < 8) w->x = 8;
            if (w->y < TITLE_H + 8) w->y = TITLE_H + 8;
            w->opened_us = emuru_time_us();
            w->desk = d.desk;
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
    }
}

static int decorated(const managed *w) { return !(w->flags & EMURU_WINDOW_UNDECORATED); }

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
        w->x = 0; w->y = TITLE_H; w->w = (int)d.width; w->h = work_height() - TITLE_H;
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
    if (d.focused == index) {
        d.focused = -1;
        for (int k = d.count - 1; k >= 0; --k)
            if (d.order[k] != index && !d.windows[d.order[k]].minimized) { focus(d.order[k]); break; }
    }
    d.dirty = 1;
}

/* Hit test a window frame at (x, y). */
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
        int right = fx + fw - (w->maximized ? 0 : BORDER);
        if (x >= right - CAPTION_W) return HIT_CLOSE;
        if (x >= right - CAPTION_W * 2) return (w->flags & EMURU_WINDOW_RESIZABLE) ? HIT_MAX : HIT_TITLE;
        if (x >= right - CAPTION_W * 3) return HIT_MIN;
        return HIT_TITLE;
    }
    if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) return HIT_CLIENT;
    return HIT_TITLE; /* border */
}

static int window_at(int x, int y, int *hit) {
    for (int k = d.count - 1; k >= 0; --k) {
        managed *w = &d.windows[d.order[k]];
        if (!shown(w)) continue;
        int h = hit_window(w, x, y);
        if (h != HIT_NONE) { *hit = h; return d.order[k]; }
    }
    *hit = HIT_NONE;
    return -1;
}

/* ---- layout of shell surfaces ------------------------------------------- */
#define START_W 660
#define START_H 640
static ui_rect start_rect(void) {
    return (ui_rect){ 0, (float)work_height() - START_H, START_W, START_H };
}
static ui_rect taskbar_button(int slot) { return (ui_rect){ 48 + 344 + 48 + slot * 48.0f, (float)work_height(), 48, TASKBAR_H }; }
static ui_rect search_rect(void) { return (ui_rect){ 48, (float)work_height(), 344, TASKBAR_H }; }
static ui_rect desktop_icon_rect(int i) { return (ui_rect){ 8, 10 + i * 96.0f, 76, 90 }; }

/* Taskbar slots: pinned apps followed by running apps that are not pinned. */
typedef struct { int app; int window; } slot;
static int taskbar_slots(slot *out, int max) {
    int n = 0;
    for (int p = 0; p < PINNED_COUNT && n < max; ++p) {
        if (pinned[p] < 0) continue;
        out[n].app = pinned[p];
        out[n].window = -1;
        for (int k = d.count - 1; k >= 0; --k)
            if (d.windows[d.order[k]].app == pinned[p] && d.windows[d.order[k]].desk == d.desk) { out[n].window = d.order[k]; break; }
        n++;
    }
    for (int k = 0; k < d.count && n < max; ++k) {
        managed *w = &d.windows[d.order[k]];
        int is_pinned = 0;
        for (int p = 0; p < PINNED_COUNT; ++p) if (w->app == pinned[p] && pinned[p] >= 0) is_pinned = 1;
        if (is_pinned || w->desk != d.desk) continue;
        out[n].app = w->app;
        out[n].window = d.order[k];
        n++;
    }
    return n;
}

/* Start menu: tiles. */
typedef struct { int app; float x, y, w, h; } tile;
static int start_tiles(tile *out) {
    ui_rect s = start_rect();
    float x0 = s.x + 320, y0 = s.y + 52;
    int n = 0;
    static const float layout[10][4] = {
        { 0, 0, 204, 100 }, { 208, 0, 100, 100 }, { 0, 104, 100, 100 }, { 104, 104, 100, 100 },
        { 208, 104, 100, 100 }, { 0, 256, 204, 100 }, { 208, 256, 100, 100 }, { 0, 360, 100, 100 },
        { 104, 360, 100, 100 }, { 208, 360, 100, 100 },
    };
    for (int i = 0; i < 10; ++i)
        if (tile_apps[i] >= 0)
            out[n++] = (tile){ tile_apps[i], x0 + layout[i][0], y0 + layout[i][1], layout[i][2], layout[i][3] };
    return n;
}

/* Alphabetical app list in Start. */
static int sorted_apps[DESK_MAX_APPS];
static void sort_apps(void) {
    for (int i = 0; i < APP_COUNT; ++i) sorted_apps[i] = i;
    for (int i = 0; i < APP_COUNT; ++i)
        for (int j = i + 1; j < APP_COUNT; ++j)
            if (strcmp(apps[sorted_apps[j]].name, apps[sorted_apps[i]].name) < 0) {
                int t = sorted_apps[i]; sorted_apps[i] = sorted_apps[j]; sorted_apps[j] = t;
            }
}

/* ---- drawing ---------------------------------------------------------------- */
static void draw_cursor(void) {
    int shape = CURSOR_ARROW;
    if (d.drag_kind >= HIT_N) {
        int k = d.drag_kind;
        shape = (k == HIT_E || k == HIT_W) ? CURSOR_WE : (k == HIT_N || k == HIT_S) ? CURSOR_NS
              : (k == HIT_NW || k == HIT_SE) ? CURSOR_NWSE : CURSOR_NESW;
    } else if (!d.drag_kind) {
        int hit;
        int index = window_at(d.mouse_x, d.mouse_y, &hit);
        if (index >= 0 && !d.start_open) {
            if (hit == HIT_E || hit == HIT_W) shape = CURSOR_WE;
            else if (hit == HIT_N || hit == HIT_S) shape = CURSOR_NS;
            else if (hit == HIT_NW || hit == HIT_SE) shape = CURSOR_NWSE;
            else if (hit == HIT_NE || hit == HIT_SW) shape = CURSOR_NESW;
        }
    }
    if (!d.cursors.handle) {
        ui_circle(&d.g, (float)d.mouse_x, (float)d.mouse_y, 5, 0xffffffff);
        return;
    }
    float hx = d.hot[shape][0], hy = d.hot[shape][1];
    ui_image(&d.g, d.cursors.handle, (float)d.cursors.width, (float)d.cursors.height,
             (ui_rect){ shape * 32.0f, 0, 32, 32 },
             (ui_rect){ d.mouse_x - hx, d.mouse_y - hy, 32, 32 }, 0xffffffff);
}

static void draw_windows(uint64_t now) {
    ui_gfx *g = &d.g;
    for (int k = 0; k < d.count; ++k) {
        int index = d.order[k];
        managed *w = &d.windows[index];
        if (!shown(w)) continue;
        int active = index == d.focused;
        int fx, fy, fw, fh;
        frame_rect(w, &fx, &fy, &fw, &fh);
        float t = (now - w->opened_us) / 180000.0f;
        if (t > 1) t = 1;
        float ease = 1 - (1 - t) * (1 - t) * (1 - t);
        if (t < 1) d.dirty = 1;
        float alpha = ease;
        /* Open animation: rise a few pixels and fade in. */
        float lift = (1 - ease) * 18;
        fy += (int)lift;
        int cy = w->y + (int)lift;
        uint32_t a8 = (uint32_t)(alpha * 255);
        if (decorated(w) && !w->maximized) {
            ui_shadow(g, fx - 2, fy + 6, fw + 4, fh + 4, 4, active ? 30 : 18, UI_ALPHA(0, (uint32_t)((active ? 120 : 70) * alpha)));
        }
        if (decorated(w)) {
            uint32_t title_bg = UI_ALPHA(0xffffff, a8);
            uint32_t border = active ? UI_ALPHA(0x2b79c9, a8) : UI_ALPHA(0xaaaaaa, a8);
            ui_fill(g, fx, fy, fw, fh, border);
            int bx = w->maximized ? 0 : BORDER;
            ui_fill(g, fx + bx, fy + bx, fw - bx * 2, TITLE_H, title_bg);
            /* App icon + title */
            ui_rect icon_box = { fx + bx + 8, fy + bx + 6, 20, 20 };
            if (w->app >= 0) {
                ui_round(g, icon_box.x, icon_box.y, 20, 20, 3, UI_ALPHA(apps[w->app].color, a8));
                ui_icon(g, i16, apps[w->app].icon, icon_box, UI_ALPHA(0xffffff, a8));
            }
            ui_text(g, f_title, fx + bx + 36, fy + bx + (TITLE_H - f_title->ascent - f_title->descent) / 2.0f,
                    active ? UI_ALPHA(0x1a1a1a, a8) : UI_ALPHA(0x6e6e6e, a8), w->title);
            /* Caption buttons */
            int hover_hit = HIT_NONE;
            if (window_at(d.mouse_x, d.mouse_y, &hover_hit) != index) hover_hit = HIT_NONE;
            float right = (float)(fx + fw - bx);
            uint32_t glyph = active ? UI_ALPHA(0x1a1a1a, a8) : UI_ALPHA(0x767676, a8);
            ui_rect close_r = { right - CAPTION_W, fy + bx, CAPTION_W, TITLE_H };
            ui_rect max_r = { right - CAPTION_W * 2, fy + bx, CAPTION_W, TITLE_H };
            ui_rect min_r = { right - CAPTION_W * 3, fy + bx, CAPTION_W, TITLE_H };
            if (hover_hit == HIT_CLOSE) ui_fill(g, close_r.x, close_r.y, close_r.w, close_r.h, d.buttons ? 0xfff1707a : 0xffe81123);
            if (hover_hit == HIT_MAX) ui_fill(g, max_r.x, max_r.y, max_r.w, max_r.h, d.buttons ? 0xffcccccc : 0xffe5e5e5);
            if (hover_hit == HIT_MIN) ui_fill(g, min_r.x, min_r.y, min_r.w, min_r.h, d.buttons ? 0xffcccccc : 0xffe5e5e5);
            ui_icon(g, i16, ICON_CLOSE, close_r, hover_hit == HIT_CLOSE ? 0xffffffff : glyph);
            if (w->flags & EMURU_WINDOW_RESIZABLE)
                ui_icon(g, i16, w->maximized ? ICON_RESTORE : ICON_MAXIMIZE, max_r, glyph);
            else
                ui_icon(g, i16, ICON_MAXIMIZE, max_r, UI_ALPHA(0xcccccc, a8));
            ui_icon(g, i16, ICON_MINIMIZE, min_r, glyph);
        }
        /* Client content: the application's GPU image. */
        ui_fill(g, w->x, cy, w->w, w->h, UI_ALPHA(0xffffff, a8));
        if (w->image && w->content_w && w->content_h) {
            uint32_t cw = w->content_w < (uint32_t)w->w ? w->content_w : (uint32_t)w->w;
            uint32_t ch = w->content_h < (uint32_t)w->h ? w->content_h : (uint32_t)w->h;
            float iw = (float)(w->image_w ? w->image_w : cw), ih = (float)(w->image_h ? w->image_h : ch);
            ui_image(g, w->image, iw, ih, (ui_rect){ 0, 0, (float)cw, (float)ch },
                     (ui_rect){ (float)w->x, (float)cy, (float)cw, (float)ch }, UI_ALPHA(0xffffff, a8));
        }
    }
}

/* Every app icon in this rice is the same thing: the app's declared colour
 * as a softly rounded tile with its declared glyph in white. */
static void app_tile(ui_gfx *g, int app, ui_rect r, ui_font *icons, uint32_t a8) {
    uint32_t color = app >= 0 ? apps[app].color : 0xff3b4350;
    uint32_t icon = app >= 0 ? apps[app].icon : ICON_APPS;
    float rad = r.w * 0.18f;
    ui_round(g, r.x, r.y, r.w, r.h, rad, UI_ALPHA(color, a8));
    ui_gradient(g, r.x, r.y, r.w, r.h * 0.5f, UI_ALPHA(0xffffff, a8 * 40 / 255), 0x00ffffff);
    ui_icon(g, icons, icon, r, UI_ALPHA(0xffffff, a8));
}

static void draw_desktop_icons(void) {
    ui_gfx *g = &d.g;
    for (int i = 0; i < DESKTOP_ICON_COUNT; ++i) {
        if (desktop_icons[i] < 0) continue;
        ui_rect r = desktop_icon_rect(i);
        int over = d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= r.y && d.mouse_y < r.y + r.h &&
                   !d.start_open;
        int selected = d.selected_icon == i;
        if (selected) { ui_fill(g, r.x, r.y, r.w, r.h, 0x6699c9ff); ui_border(g, r.x, r.y, r.w, r.h, 1, 0xaacce8ff); }
        else if (over) { ui_fill(g, r.x, r.y, r.w, r.h, 0x4099c9ff); ui_border(g, r.x, r.y, r.w, r.h, 1, 0x7099c9ff); }
        const desk_app *a = &apps[desktop_icons[i]];
        app_tile(g, desktop_icons[i], (ui_rect){ r.x + 14, r.y + 6, 48, 48 }, i32, 255);
        ui_rect label = { r.x, r.y + 58, r.w, 26 };
        float tw = ui_text_width(f_small, a->name);
        if (tw > r.w - 4) tw = r.w - 4;
        float tx = r.x + (r.w - tw) * 0.5f;
        ui_text(g, f_small, tx + 1, label.y + 1, 0xcc000000, a->name);
        ui_text(g, f_small, tx, label.y, 0xffffffff, a->name);
    }
}

static void draw_taskbar(uint64_t now) {
    ui_gfx *g = &d.g;
    float y = (float)work_height();
    ui_fill(g, 0, y, (float)d.width, TASKBAR_H, 0xf0101010);
    ui_fill(g, 0, y, (float)d.width, 1, 0x30ffffff);
    /* Start button */
    ui_rect start = { 0, y, 48, TASKBAR_H };
    int over_start = d.mouse_x < 48 && d.mouse_y >= y;
    if (d.start_open || over_start) ui_fill(g, start.x, start.y, start.w, start.h, d.start_open ? 0x30ffffff : 0x20ffffff);
    /* Emuru mark: four tiles of light. */
    float sx = 16, sy = y + 12;
    uint32_t mark = over_start || d.start_open ? 0xff4cc2ff : 0xffffffff;
    ui_fill(g, sx, sy, 7, 7, mark); ui_fill(g, sx + 8, sy, 7, 7, mark);
    ui_fill(g, sx, sy + 8, 7, 7, mark); ui_fill(g, sx + 8, sy + 8, 7, 7, mark);
    /* Search box */
    ui_rect s = search_rect();
    ui_fill(g, s.x, s.y, s.w, s.h, d.search_focus ? 0xffffffff : 0xfff3f3f3);
    ui_icon(g, i20, ICON_SEARCH, (ui_rect){ s.x + 4, s.y, 36, s.h }, 0xff333333);
    if (d.search[0]) ui_text_box(g, f_regular, (ui_rect){ s.x + 44, s.y, s.w - 50, s.h }, 0, 0xff000000, d.search);
    else ui_text_box(g, f_regular, (ui_rect){ s.x + 44, s.y, s.w - 50, s.h }, 0, 0xff5f5f5f, "Type here to search");
    if (d.search_focus && ((now / 530000) & 1) == 0) {
        float cx = s.x + 44 + ui_text_width(f_regular, d.search) + 1;
        ui_fill(g, cx, s.y + 10, 1, s.h - 20, 0xff000000);
    }
    /* Task view */
    ui_rect tv = { s.x + s.w, y, 48, TASKBAR_H };
    if (d.mouse_x >= tv.x && d.mouse_x < tv.x + tv.w && d.mouse_y >= y) ui_fill(g, tv.x, tv.y, tv.w, tv.h, 0x20ffffff);
    ui_icon(g, i20, ICON_GRID, tv, 0xffffffff);
    /* App buttons */
    slot slots[24];
    int n = taskbar_slots(slots, 24);
    for (int i = 0; i < n; ++i) {
        ui_rect r = taskbar_button(i);
        int over = d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= y;
        int running = slots[i].window >= 0;
        int active = running && slots[i].window == d.focused && !d.windows[slots[i].window].minimized;
        if (active) ui_fill(g, r.x, r.y, r.w, r.h, over ? 0x40ffffff : 0x30ffffff);
        else if (over) ui_fill(g, r.x, r.y, r.w, r.h, 0x20ffffff);
        app_tile(g, slots[i].app, (ui_rect){ r.x + 10, r.y + 6, 28, 28 }, i20, 255);
        if (running) ui_fill(g, r.x + (active ? 0 : 6), r.y + r.h - 2, active ? r.w : r.w - 12, 2, 0xff76b9ed);
    }
    /* Tray: the session chip (power menu), the clock, and the show-desktop
     * sliver. Nothing here is decorative: each one does something. */
    float right = (float)d.width - 8;
    ui_rect peek = { right, y, 8, TASKBAR_H };
    ui_fill(g, peek.x, peek.y + 8, 1, TASKBAR_H - 16, 0x50ffffff);
    if (point_in(peek)) ui_fill(g, peek.x + 1, peek.y, 7, peek.h, 0x30ffffff);
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char clock[32], date[32];
    strftime(clock, sizeof(clock), "%l:%M %p", tm);
    strftime(date, sizeof(date), "%m/%d/%Y", tm);
    char *c = clock;
    while (*c == ' ') ++c;
    float cw = fmaxf(ui_text_width(f_clock, c), ui_text_width(f_clock, date)) + 20;
    right -= cw + 4;
    d.clock_x0 = right;
    d.clock_x1 = right + cw;
    if (point_in((ui_rect){ right, y, cw, TASKBAR_H })) ui_fill(g, right, y, cw, TASKBAR_H, 0x20ffffff);
    ui_text_box(g, f_clock, (ui_rect){ right, y + 2, cw, 18 }, 1, 0xffffffff, c);
    ui_text_box(g, f_clock, (ui_rect){ right, y + 19, cw, 18 }, 1, 0xffffffff, date);
    const char *who = desk_user();
    float uw = ui_text_width(f_small, who) + 44;
    right -= uw + 4;
    d.user_x = right;
    ui_rect chip = { right, y, uw, TASKBAR_H };
    if (point_in(chip) || (d.menu.open && d.menu_slot_app == -2)) ui_fill(g, chip.x, chip.y, chip.w, chip.h, 0x20ffffff);
    ui_icon(g, i16, ICON_POWER, (ui_rect){ chip.x + 6, y, 24, TASKBAR_H }, 0xffffffff);
    ui_text_box(g, f_small, (ui_rect){ chip.x + 32, y, uw - 36, TASKBAR_H }, 0, 0xffe6e6e6, who);
    if (d.desk_count > 1) {
        char label[24];
        snprintf(label, sizeof(label), "Desktop %d", d.desk + 1);
        float lw = ui_text_width(f_small, label) + 20;
        right -= lw + 4;
        ui_text_box(g, f_small, (ui_rect){ right, y, lw, TASKBAR_H }, 1, 0xffbfd8f5, label);
    }
}

/* Task View: the open windows of this desktop as live thumbnails, and the
 * desktops themselves (switch, add) along the top. */
static ui_rect taskview_desk_rect(int i, int count) {
    float w = 180, h = 110, gap = 18;
    float total = (count + 1) * w + count * gap;
    return (ui_rect){ ((float)d.width - total) * 0.5f + i * (w + gap), 36, w, h };
}

static int taskview_windows(int *out, int max) {
    int n = 0;
    for (int k = 0; k < d.count && n < max; ++k) {
        managed *w = &d.windows[d.order[k]];
        if (w->used && w->desk == d.desk && decorated(w)) out[n++] = d.order[k];
    }
    return n;
}

static ui_rect taskview_window_rect(int i, int n) {
    int cols = n <= 1 ? 1 : n <= 4 ? 2 : 3;
    int rows = (n + cols - 1) / cols;
    float area_w = (float)d.width - 160, area_h = (float)work_height() - 240;
    float cell_w = area_w / cols, cell_h = area_h / (rows ? rows : 1);
    float x = 80 + (i % cols) * cell_w, y = 190 + (i / cols) * cell_h;
    return (ui_rect){ x + 16, y + 16, cell_w - 32, cell_h - 48 };
}

static void draw_taskview(void) {
    if (!d.taskview_open) return;
    ui_gfx *g = &d.g;
    ui_fill(g, 0, 0, (float)d.width, (float)work_height(), 0xd8101418);
    for (int i = 0; i <= d.desk_count && i < MAX_DESKS; ++i) {
        ui_rect r = taskview_desk_rect(i, d.desk_count);
        int over = point_in(r);
        if (i == d.desk_count) {
            ui_round(g, r.x, r.y, r.w, r.h, 8, over ? 0x40ffffff : 0x20ffffff);
            ui_icon(g, i32, ICON_ADD, (ui_rect){ r.x, r.y, r.w, r.h - 24 }, 0xffffffff);
            ui_text_box(g, f_small, (ui_rect){ r.x, r.y + r.h - 34, r.w, 24 }, 1, 0xffffffff, "New desktop");
            continue;
        }
        if (d.wallpaper.handle)
            ui_image(g, d.wallpaper.handle, (float)d.wallpaper.width, (float)d.wallpaper.height,
                     (ui_rect){ 0, 0, (float)d.wallpaper.width, (float)d.wallpaper.height }, r, 0xffffffff);
        if (i == d.desk) ui_border(g, r.x - 3, r.y - 3, r.w + 6, r.h + 6, 3, 0xff4cc2ff);
        else if (over) ui_border(g, r.x - 2, r.y - 2, r.w + 4, r.h + 4, 2, 0x80ffffff);
        int count = 0;
        for (int k = 0; k < MAX_WINDOWS; ++k) if (d.windows[k].used && d.windows[k].desk == i) count++;
        char label[32];
        snprintf(label, sizeof(label), "Desktop %d \xc2\xb7 %d", i + 1, count);
        ui_text_box(g, f_small, (ui_rect){ r.x, r.y + r.h + 4, r.w, 22 }, 1, 0xffffffff, label);
    }
    int list[MAX_WINDOWS];
    int n = taskview_windows(list, MAX_WINDOWS);
    if (!n) ui_text_box(g, f_semibold, (ui_rect){ 0, 300, (float)d.width, 40 }, 1, 0xffcfd8e3, "No windows on this desktop");
    for (int i = 0; i < n; ++i) {
        managed *w = &d.windows[list[i]];
        ui_rect cell = taskview_window_rect(i, n);
        float iw = (float)(w->content_w ? w->content_w : (uint32_t)w->w), ih = (float)(w->content_h ? w->content_h : (uint32_t)w->h);
        float scale = fminf(0.8f, fminf(cell.w / iw, (cell.h - 34) / ih));
        float tw = iw * scale, th = ih * scale;
        ui_rect img = { cell.x + (cell.w - tw) * 0.5f, cell.y + 34 + (cell.h - 34 - th) * 0.5f, tw, th };
        int over = point_in((ui_rect){ img.x, img.y - 34, img.w, img.h + 34 });
        ui_shadow(g, img.x, img.y + 6, img.w, img.h, 4, 20, 0x80000000);
        if (over) ui_border(g, img.x - 3, img.y - 37, img.w + 6, img.h + 40, 3, 0xff4cc2ff);
        app_tile(g, w->app, (ui_rect){ img.x, img.y - 30, 24, 24 }, i16, 255);
        ui_text_box(g, f_regular, (ui_rect){ img.x + 32, img.y - 32, img.w - 32, 28 }, 0, 0xffffffff, w->title);
        ui_fill(g, img.x, img.y, img.w, img.h, 0xffffffff);
        if (w->image)
            ui_image(g, w->image, (float)(w->image_w ? w->image_w : iw), (float)(w->image_h ? w->image_h : ih),
                     (ui_rect){ 0, 0, iw, ih }, img, 0xffffffff);
    }
}

static void switch_desk(int desk) {
    if (desk < 0 || desk >= d.desk_count || desk == d.desk) return;
    d.desk = desk;
    d.focused = -1;
    for (int k = d.count - 1; k >= 0; --k)
        if (shown(&d.windows[d.order[k]])) { focus(d.order[k]); break; }
    d.dirty = 1;
}

static void taskview_press(void) {
    for (int i = 0; i <= d.desk_count && i < MAX_DESKS; ++i) {
        if (!point_in(taskview_desk_rect(i, d.desk_count))) continue;
        if (i == d.desk_count) { d.desk_count++; switch_desk(i); }
        else { switch_desk(i); d.taskview_open = 0; }
        return;
    }
    int list[MAX_WINDOWS];
    int n = taskview_windows(list, MAX_WINDOWS);
    for (int i = 0; i < n; ++i) {
        ui_rect cell = taskview_window_rect(i, n);
        if (point_in(cell)) {
            d.windows[list[i]].minimized = 0;
            focus(list[i]);
            d.taskview_open = 0;
            return;
        }
    }
    d.taskview_open = 0;
}

static void draw_start(uint64_t now) {
    ui_gfx *g = &d.g;
    if (d.start_anim <= 0.001f) return;
    float t = d.start_anim;
    float ease = 1 - (1 - t) * (1 - t);
    ui_rect s = start_rect();
    float drop = (1 - ease) * 40;
    s.y += drop;
    uint32_t a = (uint32_t)(ease * 255);
    ui_clip_push(g, s.x, s.y - 20, s.w + 40, s.h + 20 - drop);
    ui_shadow(g, s.x, s.y, s.w, s.h, 0, 24, UI_ALPHA(0, a * 120 / 255));
    ui_fill(g, s.x, s.y, s.w, s.h, UI_ALPHA(0x1f1f1f, a * 245 / 255));
    /* Left rail */
    const uint32_t rail_icons[] = { ICON_APPS, ICON_PERSON, ICON_DOCUMENT, ICON_PHOTOS, ICON_SETTINGS, ICON_POWER };
    for (int i = 0; i < 6; ++i) {
        float ry = i == 0 ? s.y + 4 : s.y + s.h - (6 - i) * 48.0f;
        ui_rect r = { s.x, ry, 48, 48 };
        int over = d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= r.y && d.mouse_y < r.y + r.h;
        if (over) ui_fill(g, r.x, r.y, r.w, r.h, 0x20ffffff);
        ui_icon(g, i20, rail_icons[i], r, UI_ALPHA(0xffffff, a));
    }
    d.start_hover = -1;
    if (d.search[0]) {
        /* Search results replace the list and tiles: best match first, as a
         * large card, then every other app whose name matches. */
        int hits[DESK_MAX_APPS], m = 0;
        for (int i = 0; i < APP_COUNT; ++i)
            if (emuru_strcasestr(apps[sorted_apps[i]].name, d.search)) hits[m++] = sorted_apps[i];
        float x0 = s.x + 64, y0 = s.y + 24, cw = s.w - 96;
        if (!m) {
            char none[96];
            snprintf(none, sizeof(none), "No apps match \"%s\"", d.search);
            ui_text(g, f_semibold, x0, y0, UI_ALPHA(0xffffff, a), none);
            ui_text(g, f_small, x0, y0 + 30, UI_ALPHA(0xb4b4b4, a), "Try a shorter name, like \"term\" or \"note\".");
        } else {
            ui_text(g, f_small, x0, y0, UI_ALPHA(0xc8c8c8, a), "Best match");
            ui_rect best = { x0 - 8, y0 + 26, cw + 16, 84 };
            const desk_app *app = &apps[hits[0]];
            int over = point_in(best);
            ui_fill(g, best.x, best.y, best.w, best.h, over ? 0x30ffffff : 0x1effffff);
            ui_fill(g, best.x, best.y, 3, best.h, UI_ALPHA(0x4cc2ff, a));
            app_tile(g, hits[0], (ui_rect){ best.x + 18, best.y + 14, 56, 56 }, i32, a);
            ui_text(g, f_semibold, best.x + 92, best.y + 20, UI_ALPHA(0xffffff, a), app->name);
            ui_text(g, f_small, best.x + 92, best.y + 46, UI_ALPHA(0xc8c8c8, a), "App  \xc2\xb7  press Enter to open");
            if (over) d.start_hover = hits[0];
            if (m > 1) ui_text(g, f_small, x0, best.y + best.h + 22, UI_ALPHA(0xc8c8c8, a), "Apps");
            for (int i = 1; i < m; ++i) {
                ui_rect r = { x0 - 8, best.y + best.h + 44 + (i - 1) * 40.0f, cw + 16, 40 };
                if (r.y + r.h > s.y + s.h - 8) break;
                const desk_app *other = &apps[hits[i]];
                int o = point_in(r);
                if (o) { ui_fill(g, r.x, r.y, r.w, r.h, 0x20ffffff); d.start_hover = hits[i]; }
                app_tile(g, hits[i], (ui_rect){ r.x + 12, r.y + 4, 32, 32 }, i20, a);
                ui_text_box(g, f_regular, (ui_rect){ r.x + 56, r.y, r.w - 56, r.h }, 0, UI_ALPHA(0xffffff, a), other->name);
            }
        }
        ui_clip_pop(g);
        return;
    }
    /* App list (alphabetical, with letter headers like Windows 10). It
     * scrolls with the wheel inside its own clip; the edge fades out. */
    ui_rect list = { s.x + 48, s.y + 8, 268, s.h - 16 };
    float content = 0;
    {
        char prev = 0;
        for (int i = 0; i < APP_COUNT; ++i) {
            if (apps[sorted_apps[i]].name[0] != prev) { prev = apps[sorted_apps[i]].name[0]; content += 36; }
            content += 40;
        }
    }
    d.start_scroll_max = content + 8 > list.h ? content + 8 - list.h : 0;
    if (d.start_scroll > d.start_scroll_max) d.start_scroll = d.start_scroll_max;
    if (d.start_scroll < 0) d.start_scroll = 0;
    ui_clip_push(g, list.x, list.y, list.w, list.h);
    float ly = list.y + 4 - d.start_scroll;
    char last = 0;
    for (int i = 0; i < APP_COUNT; ++i) {
        const desk_app *app = &apps[sorted_apps[i]];
        if (app->name[0] != last) {
            last = app->name[0];
            char letter[2] = { last, 0 };
            ui_text_box(g, f_semibold, (ui_rect){ list.x + 12, ly, 40, 36 }, 0, UI_ALPHA(0xffffff, a), letter);
            ly += 36;
        }
        ui_rect r = { list.x, ly, 260, 40 };
        int over = point_in(r) && d.mouse_y >= list.y && d.mouse_y < list.y + list.h;
        if (over) { ui_fill(g, r.x, r.y, r.w, r.h, 0x20ffffff); d.start_hover = sorted_apps[i]; }
        app_tile(g, sorted_apps[i], (ui_rect){ r.x + 12, r.y + 4, 32, 32 }, i20, a);
        ui_text_box(g, f_regular, (ui_rect){ r.x + 56, r.y, r.w - 56, r.h }, 0, UI_ALPHA(0xffffff, a), app->name);
        ly += 40;
    }
    if (d.start_scroll_max > 0) {
        /* Fades hint at more content above/below; thin scrollbar on hover. */
        if (d.start_scroll > 1) ui_gradient(g, list.x, list.y, list.w, 24, UI_ALPHA(0x1f1f1f, a), 0x001f1f1f);
        if (d.start_scroll < d.start_scroll_max - 1)
            ui_gradient(g, list.x, list.y + list.h - 32, list.w, 32, 0x001f1f1f, UI_ALPHA(0x1f1f1f, a));
        if (point_in(list)) {
            float th = list.h * list.h / (content + 8);
            float ty = list.y + (list.h - th) * d.start_scroll / d.start_scroll_max;
            ui_round(g, list.x + list.w - 6, ty + 2, 3, th - 4, 1.5f, 0x90ffffff);
        }
    }
    ui_clip_pop(g);
    /* Tiles */
    ui_text(g, f_regular, s.x + 320, s.y + 18, UI_ALPHA(0xffffff, a), "Life at a glance");
    ui_text(g, f_regular, s.x + 320, s.y + 18 + 256, UI_ALPHA(0xffffff, a), "Play and explore");
    tile tiles[16];
    int n = start_tiles(tiles);
    for (int i = 0; i < n; ++i) {
        tile *tl = &tiles[i];
        float ty = tl->y + drop;
        int over = d.mouse_x >= tl->x && d.mouse_x < tl->x + tl->w && d.mouse_y >= ty && d.mouse_y < ty + tl->h;
        const desk_app *app = &apps[tl->app];
        ui_fill(g, tl->x, ty, tl->w, tl->h, UI_ALPHA(app->color, a));
        /* Bottom scrim: keeps the white label >= 4.5:1 on light tile colours. */
        ui_gradient(g, tl->x, ty + tl->h - 34, tl->w, 34, 0x00000000, UI_ALPHA(0x000000, a * 96 / 255));
        if (over) { ui_fill(g, tl->x, ty, tl->w, tl->h, 0x20ffffff); ui_border(g, tl->x, ty, tl->w, tl->h, 2, 0x80ffffff); }
        if (tl->app == app_by_command("harvard") && tl->w > 150) {
            /* Live tile: Harvard crest teaser */
            ui_icon(g, i48, ICON_SCHOOL, (ui_rect){ tl->x + 10, ty + 10, 64, 64 }, UI_ALPHA(0xffffff, a));
            ui_text(g, f_semibold, tl->x + 82, ty + 22, UI_ALPHA(0xffffff, a), "VERITAS");
            ui_text(g, f_small, tl->x + 82, ty + 46, UI_ALPHA(0xffd7dc, a), "Harvard in 3D");
        } else {
            ui_icon(g, i32, app->icon, (ui_rect){ tl->x, ty, tl->w, tl->h - 18 }, UI_ALPHA(0xffffff, a));
        }
        ui_text(g, f_small, tl->x + 8, ty + tl->h - 22, UI_ALPHA(0xffffff, a), app->name);
    }
    ui_clip_pop(g);
    (void)now;
}

static void draw_toast(uint64_t now) {
    if (now >= d.toast_until) return;
    ui_gfx *g = &d.g;
    float remaining = (d.toast_until - now) / 1000000.0f;
    float appear = fminf(1.0f, (6.0f - remaining) / 0.25f);
    float fade = fminf(1.0f, remaining / 0.4f);
    float t = fminf(appear, fade);
    float w = 364, h = 104;
    float x = d.width - w - 12 + (1 - t) * 60, y = work_height() - h - 12;
    uint32_t a = (uint32_t)(t * 255);
    ui_shadow(g, x, y, w, h, 0, 20, UI_ALPHA(0, a / 2));
    ui_fill(g, x, y, w, h, UI_ALPHA(0x1f1f1f, a));
    ui_round(g, x + 16, y + 18, 32, 32, 4, UI_ALPHA(0x0078d7, a));
    ui_icon(g, i20, ICON_INFO, (ui_rect){ x + 16, y + 18, 32, 32 }, UI_ALPHA(0xffffff, a));
    ui_text(g, f_semibold, x + 62, y + 16, UI_ALPHA(0xffffff, a), d.toast_title);
    ui_text(g, f_small, x + 62, y + 44, UI_ALPHA(0xcfcfcf, a), d.toast_body);
    d.dirty = 1;
}

static desk_style menu_style(void) {
    return (desk_style){ .bg = 0xf22b2b2b, .border = 0x40ffffff, .text = 0xffffffff, .dim = 0xffb8b8b8, .hover = 0x24ffffff,
                         .accent = 0xff4cc2ff, .shadow = 0x90000000, .radius = 6, .row_h = 34, .pad = 6,
                         .font = f_regular, .small = f_small, .icons = i16 };
}

static void apply_settings(void) {
    if (strcmp(d.wallpaper_path, d.settings.wallpaper) || !d.wallpaper.handle) {
        if (d.wallpaper.handle && d.wallpaper.handle != d.bloom.handle) rl_destroy(d.wallpaper.handle);
        d.wallpaper = d.bloom;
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
    desk_menu_page(&d.menu, page, apps, app_count, &d.settings, &windows_info);
    desk_menu_show(&d.menu, x, y, (float)d.width, (float)work_height(), &st);
}

static void open_power_menu(float x, float y) {
    d.menu_slot_app = -2;
    open_menu_page(DESK_PAGE_POWER, x, y);
}

enum { M_W_CLOSE = 500, M_W_MAX, M_W_MIN, M_W_NEW, M_W_DESK = 510 };
static void open_window_menu(int index, float x, float y) {
    desk_style st = menu_style();
    managed *w = &d.windows[index];
    desk_menu_clear(&d.menu);
    snprintf(d.menu.title, sizeof(d.menu.title), "%s", w->title[0] ? w->title : "Window");
    d.menu_window = index;
    d.menu_slot_app = -1;
    desk_menu_add(&d.menu, M_W_MIN, "Minimize", ICON_MINIMIZE, "win+down");
    desk_menu_add(&d.menu, M_W_MAX, w->maximized ? "Restore" : "Maximize", ICON_MAXIMIZE, "win+up")->enabled =
        (w->flags & EMURU_WINDOW_RESIZABLE) != 0;
    for (int k = 0; k <= d.desk_count && k < MAX_DESKS; ++k) {
        if (k == w->desk) continue;
        char label[40];
        if (k == d.desk_count) snprintf(label, sizeof(label), "Move to a new desktop");
        else snprintf(label, sizeof(label), "Move to Desktop %d", k + 1);
        desk_item *it = desk_menu_add(&d.menu, M_W_DESK + k, label, ICON_DESKTOP, 0);
        if (!it) break;
    }
    desk_menu_add(&d.menu, M_W_CLOSE, "Close", ICON_CLOSE, "alt+f4")->separator = 1;
    desk_menu_show(&d.menu, x, y, (float)d.width, (float)work_height(), &st);
}

static void open_slot_menu(slot *sl, float x) {
    desk_style st = menu_style();
    desk_menu_clear(&d.menu);
    d.menu_window = sl->window;
    d.menu_slot_app = sl->app;
    if (sl->app >= 0) snprintf(d.menu.title, sizeof(d.menu.title), "%s", apps[sl->app].name);
    desk_menu_add(&d.menu, M_W_NEW, "New window", ICON_ADD, 0);
    if (sl->window >= 0) desk_menu_add(&d.menu, M_W_CLOSE, "Close window", ICON_CLOSE, 0);
    desk_menu_show(&d.menu, x, (float)work_height(), (float)d.width, (float)work_height(), &st);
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
    if (id == M_W_NEW) { launch(d.menu_slot_app); return; }
    managed *w = d.menu_window >= 0 && d.windows[d.menu_window].used ? &d.windows[d.menu_window] : 0;
    if (!w) return;
    if (id >= M_W_DESK && id < M_W_DESK + MAX_DESKS) {
        int k = id - M_W_DESK;
        if (k >= d.desk_count) d.desk_count = k + 1;
        w->desk = k;
        if (d.focused == d.menu_window) d.focused = -1;
        d.dirty = 1;
        return;
    }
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
    ui_gfx_begin(g, capture_target ? capture_target : d.display, d.width, d.height, 1, 0xff0a2a5a);
    if (desk_live_draw(d.wallpaper_path, g, 0, 0, (float)d.width, (float)work_height(), (float)d.width, (float)d.height, now)) {
        d.dirty = 1;
    } else if (d.wallpaper.handle)
        ui_image(g, d.wallpaper.handle, (float)d.wallpaper.width, (float)d.wallpaper.height,
                 (ui_rect){ 0, 0, (float)d.wallpaper.width, (float)d.wallpaper.height },
                 (ui_rect){ 0, 0, (float)d.width, (float)d.height }, 0xffffffff);
    draw_desktop_icons();
    draw_windows(now);
    draw_taskview();
    draw_taskbar(now);
    draw_start(now);
    draw_toast(now);
    desk_style st = menu_style();
    desk_menu_draw(g, &d.menu, d.mouse_x, d.mouse_y, &st);
    if (d.lock.locked) {
        st.bg = 0xff0b1a33;
        st.radius = 4;
        desk_lock_draw(g, &d.lock, (float)d.width, (float)d.height, &st, ui_font_get("ui-light", 96), now);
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

static void toggle_start(void) {
    d.start_open = !d.start_open;
    d.start_scroll = 0;
    d.search_focus = d.start_open;
    if (!d.start_open) d.search[0] = 0;
    d.dirty = 1;
}

static int point_in(ui_rect r) {
    return d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= r.y && d.mouse_y < r.y + r.h;
}

static void activate_slot(slot *s) {
    if (s->window < 0) { launch(s->app); return; }
    managed *w = &d.windows[s->window];
    if (w->minimized) { w->minimized = 0; w->opened_us = emuru_time_us(); focus(s->window); }
    else if (d.focused == s->window) minimize(s->window);
    else focus(s->window);
}

static void search_launch(void) {
    for (int i = 0; i < APP_COUNT; ++i)      /* same order as the results shown in Start */
        if (d.search[0] && emuru_strcasestr(apps[sorted_apps[i]].name, d.search)) { launch(sorted_apps[i]); break; }
    d.search[0] = 0;
    d.start_open = 0;
    d.search_focus = 0;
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
    if (d.taskview_open && d.mouse_y < work_height()) { taskview_press(); return; }
    /* Start menu */
    if (d.start_open) {
        ui_rect s = start_rect();
        if (point_in(s)) {
            if (d.start_hover >= 0) { launch(d.start_hover); toggle_start(); return; }
            tile tiles[16];
            int n = d.search[0] ? 0 : start_tiles(tiles);
            for (int i = 0; i < n; ++i)
                if (point_in((ui_rect){ tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h })) {
                    launch(tiles[i].app); toggle_start(); return;
                }
            /* Rail: account (lock), documents and pictures (Files),
             * settings, power. */
            if (d.mouse_x < s.x + 48) {
                int row = (int)((s.y + s.h - d.mouse_y) / 48);
                if (row == 1) { launch(app_by_command("settings")); toggle_start(); }
                else if (row == 2 || row == 3) { launch(app_by_command("files")); toggle_start(); }
                else if (row == 4) { toggle_start(); d.lock.locked = 1; }
                else if (row == 0) { open_power_menu(s.x + 48, s.y + s.h - 48); }
            }
            return;
        }
        if (!(d.mouse_y >= work_height() && d.mouse_x < 48 + 344)) { d.start_open = 0; d.search_focus = 0; d.dirty = 1; }
    }
    /* Taskbar */
    if (d.mouse_y >= work_height()) {
        if (d.mouse_x < 48) { toggle_start(); return; }
        if (point_in(search_rect())) { if (!d.start_open) toggle_start(); d.search_focus = 1; return; }
        ui_rect tv = { search_rect().x + search_rect().w, (float)work_height(), 48, TASKBAR_H };
        if (point_in(tv)) { d.taskview_open = !d.taskview_open; d.start_open = 0; d.dirty = 1; return; }
        if (d.clock_x1 > 0 && d.mouse_x >= d.clock_x0 && d.mouse_x < d.clock_x1) {
            launch(app_by_command("calendar"));
            return;
        }
        if (d.user_x > 0 && d.mouse_x >= d.user_x && d.mouse_x < (int)d.width - 8) {
            open_power_menu(d.user_x, (float)work_height());
            return;
        }
        slot slots[24];
        int n = taskbar_slots(slots, 24);
        static desk_tapper tap;
        for (int i = 0; i < n; ++i)
            if (point_in(taskbar_button(i))) {
                if (desk_tap(&tap, 1000 + slots[i].app, d.mouse_x, d.mouse_y, now, d.settings.double_click_ms))
                    activate_slot(&slots[i]);
                return;
            }
        if (d.mouse_x >= (int)d.width - 8) {
            for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used) d.windows[i].minimized = 1;
            d.focused = -1;
            d.dirty = 1;
        }
        return;
    }
    /* Windows */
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
    /* Desktop icons */
    for (int i = 0; i < DESKTOP_ICON_COUNT; ++i) {
        if (desktop_icons[i] >= 0 && point_in(desktop_icon_rect(i))) {
            /* Single click opens when "tap to click" is on (touchpads),
             * otherwise the classic double click. */
            static desk_tapper icon_tap;
            int fresh = desk_tap(&icon_tap, i, d.mouse_x, d.mouse_y, now, d.settings.double_click_ms);
            /* Single-click mode opens on the first tap (and ignores the second
             * tap of a double tap); classic mode opens on a double tap. */
            if (d.settings.tap_to_click ? fresh : !fresh) launch(desktop_icons[i]);
            d.selected_icon = i;
            d.dirty = 1;
            return;
        }
    }
    d.selected_icon = -1;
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
        /* Aero snap: top edge maximizes, sides tile halves. */
        if (d.mouse_y <= 1 && (w->flags & EMURU_WINDOW_RESIZABLE)) maximize(w, 1);
        else if ((d.mouse_x <= 1 || d.mouse_x >= (int)d.width - 2) && (w->flags & EMURU_WINDOW_RESIZABLE)) {
            w->restore_x = d.drag_wx; w->restore_y = d.drag_wy; w->restore_w = d.drag_ww; w->restore_h = d.drag_wh;
            w->w = (int)d.width / 2 - BORDER * 2;
            w->h = work_height() - TITLE_H - BORDER * 2;
            w->x = d.mouse_x <= 1 ? BORDER : (int)d.width / 2 + BORDER;
            w->y = TITLE_H + BORDER;
            configure(w);
        }
    }
    d.drag_kind = 0;
    d.press_window = -1;
    d.press_hit = HIT_NONE;
    d.dirty = 1;
}

static void motion(void) {
    if (d.drag_kind && d.drag_window >= 0) {
        managed *w = &d.windows[d.drag_window];
        int dx = d.mouse_x - d.drag_x, dy = d.mouse_y - d.drag_y;
        if (d.drag_kind == HIT_TITLE) {
            if (w->maximized && (abs(dx) > 4 || abs(dy) > 4)) {
                /* Drag out of maximized: restore under the cursor. */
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
                if (w->y < TITLE_H) w->y = TITLE_H;
                if (w->y > work_height() - 8) w->y = work_height() - 8;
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
            if (ww != w->w || hh != w->h) {
                w->w = ww; w->h = hh;
                configure(w);
            }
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
    if (index >= 0 && hit == HIT_CLIENT && !d.start_open)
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
    static int meta_used;
    if (code == EMURU_KEY_LEFTMETA || code == EMURU_KEY_RIGHTMETA) {
        if (pressed) meta_used = 0;
        else if (!meta_used) toggle_start();
        return;
    }
    if (pressed && d.taskview_open && code == EMURU_KEY_ESC) { d.taskview_open = 0; d.dirty = 1; return; }
    if (pressed && (e->modifiers & EMURU_MOD_ALT) && code == EMURU_KEY_F4) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        if (d.focused >= 0) close_window(&d.windows[d.focused]);
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_ALT) && code == EMURU_KEY_TAB) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        /* Cycle to the bottom-most visible window. */
        for (int k = 0; k < d.count; ++k) {
            int index = d.order[k];
            if (index != d.focused) { d.windows[index].minimized = 0; focus(index); break; }
        }
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_CTRL) && (e->modifiers & EMURU_MOD_ALT) && code == 20 /* T */) {
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        launch(app_by_command("terminal"));
        return;
    }
    if (pressed && (e->modifiers & EMURU_MOD_META)) {
        meta_used = 1;
        if (e->value != 1) return;   /* act on the press, never on auto-repeat */
        if (code == 38 /* L */) { d.lock.locked = 1; d.start_open = 0; d.dirty = 1; return; }
        if (code == EMURU_KEY_TAB) { d.taskview_open = !d.taskview_open; d.start_open = 0; d.dirty = 1; return; }
        if ((e->modifiers & EMURU_MOD_CTRL) && (code == EMURU_KEY_LEFT || code == EMURU_KEY_RIGHT)) {
            int next = d.desk + (code == EMURU_KEY_RIGHT ? 1 : -1);
            if (next >= d.desk_count && next < MAX_DESKS) d.desk_count = next + 1;
            switch_desk(next);
            return;
        }
        if (code == 32 /* D */) { for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used) d.windows[i].minimized = 1; d.focused = -1; }
        if (code == 18 /* E */) launch(app_by_command("files"));
        if (code == EMURU_KEY_UP && d.focused >= 0) maximize(&d.windows[d.focused], 1);
        if (code == EMURU_KEY_DOWN && d.focused >= 0) {
            if (d.windows[d.focused].maximized) maximize(&d.windows[d.focused], 0); else minimize(d.focused);
        }
        d.dirty = 1;
        return;
    }
    if (d.start_open && d.search_focus) {
        if (!pressed) return;
        size_t len = strlen(d.search);
        if (code == EMURU_KEY_ESC) { d.start_open = 0; d.search_focus = 0; d.search[0] = 0; }
        else if (desk_query_edit(d.search, sizeof(d.search), code, e->modifiers)) {}
        else if (code == EMURU_KEY_ENTER) search_launch();
        else {
            uint32_t text = emuru_key_text(code, e->modifiers);
            if (text >= 32 && text < 127 && len + 1 < sizeof(d.search)) { d.search[len] = (char)text; d.search[len + 1] = 0; }
        }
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
    if (d.start_open) {
        if (point_in(start_rect())) { d.start_scroll -= delta * 48.0f; d.dirty = 1; }
        return;
    }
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
    d.selected_icon = -1;
    rl_device_info info;
    if (rl_query(&info) || info.backend == RL_BACKEND_NONE) {
        printf("desktop: no Rayleigh device\n");
        return 1;
    }
    d.backend = (int)info.backend;
    /* A previous desktop (rice switch) may still be exiting: retry briefly. */
    int acquired = 0;
    for (int attempt = 0; attempt < 60 && !acquired; ++attempt) {
        if (!rl_display_acquire(&d.display, &d.width, &d.height) && !emuru_compositor_claim()) acquired = 1;
        else emuru_sleep_us(100000);
    }
    if (!acquired) { printf("desktop: display busy\n"); return 1; }
    ui_gfx_init(&d.g);
    f_regular = ui_font_get("ui-regular", 15);
    f_small = ui_font_get("ui-regular", 13);
    f_semibold = ui_font_get("ui-semibold", 15);
    f_title = ui_font_get("ui-regular", 14);
    f_clock = ui_font_get("ui-regular", 12);
    i16 = ui_font_get("icons", 16);
    i20 = ui_font_get("icons", 20);
    i32 = ui_font_get("icons", 32);
    i48 = ui_font_get("icons", 48);
    app_count = desk_apps_load(apps, DESK_MAX_APPS);
    for (int i = 0; i < PINNED_COUNT; ++i) pinned[i] = app_by_command(pinned_commands[i]);
    for (int i = 0; i < DESKTOP_ICON_COUNT; ++i) desktop_icons[i] = app_by_command(desktop_commands[i]);
    for (int i = 0; i < 10; ++i) tile_apps[i] = app_by_command(tile_commands[i]);
    d.desk_count = 1;
    load_image("/system/assets/wall-bloom.img", &d.bloom, 0);
    desk_settings_load(&d.settings, 0);
    d.cursor_dark = -1;
    apply_settings();
    sort_apps();
    d.mouse_x = (int)d.width / 2;
    d.mouse_y = (int)d.height / 2;
    d.boot_us = emuru_time_us();
    char body[128];
    snprintf(body, sizeof(body), "%s · %u CPUs", info.backend == RL_BACKEND_GPU ? "Host GPU via Rayleigh + VirGL" : "CPU via Rayleigh software", info.cpu_count);
    toast("Welcome to Emuru", body);
    printf("EMURU: desktop online %ux%u backend=%u rice=windows\n", d.width, d.height, info.backend);
    d.dirty = 1;
    uint64_t last_reap = 0, last_clock = 0;
    for (;;) {
        emuru_input_event events[64];
        uint64_t timeout = d.dirty || d.start_open != (d.start_anim > 0.999f) ? 4000 : 50000;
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
                    if (d.mouse_y >= work_height()) {
                        if (e->value) {
                            slot slots[24];
                            int ns = taskbar_slots(slots, 24), done = 0;
                            for (int k = 0; k < ns && !done; ++k)
                                if (point_in(taskbar_button(k))) { open_slot_menu(&slots[k], taskbar_button(k).x); done = 1; }
                            if (!done) open_power_menu((float)d.mouse_x, (float)work_height());
                        }
                    } else if (index >= 0 && hit == HIT_CLIENT && !d.menu.open) {
                        post_pointer(&d.windows[index], EMURU_EVENT_BUTTON, EMURU_BUTTON_RIGHT, e->value);
                    } else if (e->value && d.menu.open) {
                        d.menu.open = 0;
                    } else if (e->value && index >= 0) {
                        open_window_menu(index, (float)d.mouse_x, (float)d.mouse_y);
                    } else if (e->value && !d.start_open) {
                        d.menu_slot_app = -1;
                        open_menu_page(DESK_PAGE_MAIN, (float)d.mouse_x, (float)d.mouse_y);
                    }
                }
                break;
            case EMURU_INPUT_WHEEL: wheel(e->value); break;
            case EMURU_INPUT_KEY: key(e); break;
            }
            d.dirty = 1;
        }
        sync_windows();
        uint64_t now = emuru_time_us();
        /* Start menu animation */
        float target = d.start_open ? 1.0f : 0.0f;
        if (d.start_anim != target) {
            float step = 0.12f;
            d.start_anim += d.start_open ? step : -step;
            if (d.start_anim > 1) d.start_anim = 1;
            if (d.start_anim < 0) d.start_anim = 0;
            d.dirty = 1;
        }
        if (now - last_reap > 500000) { reap_children(); last_reap = now; }
        if (desk_settings_poll(&d.settings, 0, now)) apply_settings();
        desk_note note;
        if (desk_notify_poll(&note, now >= d.toast_until, now)) toast(note.title[0] ? note.title : note.app, note.body);
        if (desk_capture_requested(now)) { d.capture_pending = 1; d.dirty = 1; }
        if (now - last_clock > 1000000) { last_clock = now; d.dirty = 1; }
        if (d.search_focus) d.dirty = 1;
        if (d.dirty) {
            /* Pace composition to ~60 Hz; input keeps flowing meanwhile. */
            static uint64_t last_render;
            if (now - last_render < 15000) continue;
            last_render = now;
            d.dirty = 0;
            render();
            static uint64_t frames, window_start;
            frames++;
            if (!window_start) window_start = now;
            if (now - window_start > 2000000) {
                emuru_log("desktop: %lu frames in %lu ms, %d windows", (unsigned long)frames,
                          (unsigned long)((now - window_start) / 1000), d.count);
                frames = 0;
                window_start = now;
            }
        }
    }
}
