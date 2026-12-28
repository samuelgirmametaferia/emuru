/* Ledger — the Emuru desktop.
 *
 * A tiling compositor drawn in ink on paper. An empty workspace shows the
 * access matrix: every running program against every authority it holds, read
 * from the kernel's capability tables once a second. Around it, for somebody
 * who has only a mouse: a welcome with the best things to try and a dock. The same nine letters sit
 * in every title bar, in the same order, the way a Unix listing shows a mode:
 *
 *     r read files    w write files   x start programs
 *     a ask the ark   t trace kernel  n network
 *     m move/topics   g draw (GPU)    i read input
 *
 * Colour carries one meaning, authority refused. Nothing animates that is not
 * itself changing.
 *
 * Keys: Super = launcher, Super+Enter = terminal, Super+1..9 = workspace,
 *       Super+Shift+1..9 = send window, Super+T = tile/float, Super+F = zoom,
 *       Super+J/K = focus, Super+Q = close, Super+L = lock, Alt+F4 = close.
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
#include <emuru/ark.h>

#define MAX_WINDOWS 48
#define BAR_H 30
#define TITLE_H 28
#define BORDER 1
#define GAP 8
#define RESIZE_GRIP 6
#define CAPTION_W 32
#define MAX_WS 9

enum { CURSOR_ARROW, CURSOR_IBEAM, CURSOR_WE, CURSOR_NS, CURSOR_NWSE, CURSOR_NESW, CURSOR_HAND, CURSOR_BUSY };
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_MIN, HIT_MAX, HIT_CLOSE,
       HIT_N, HIT_S, HIT_E, HIT_W, HIT_NE, HIT_NW, HIT_SE, HIT_SW };

#define C_FIELD   0xffd4d7d3u
#define C_PAPER   0xfff7f8f6u
#define C_INK     0xff16191au
#define C_DIM     0xff4e5553u      /* 5.3:1 on the field */
#define C_RULE    0xff9da39fu
#define C_HOVER   0xffc3c8c2u
#define C_REFUSED 0xffb3261eu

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
} managed;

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
    int palette_top;
    int hover_bar;            /* 0 none, 1 wordmark, 2.. workspaces, 20 mode, 21 power */
    desk_settings settings;
    desk_menu menu;
    desk_lock lock;
    rl_image_info wallpaper;
    char wallpaper_path[128];
    int cursor_dark;
    float power_x;            /* left edge of the session name */
    int capture_pending;      /* render the next frame into a screenshot */
    float clock_x0, clock_x1; /* date and time in the bar: opens Calendar */
    int menu_window;          /* window a title-bar menu acts on */
    int welcomed;             /* the welcome was put away */
} d;

#define LEDGER_WIDGETS DESK_WIDGETS_DEFAULT

static ui_font *f_ui, *f_bold, *f_small, *f_big, *f_head, *f_mono, *f_clock, *i14, *i16, *i32;

/* ---- helpers --------------------------------------------------------------- */
static void toast(const char *title, const char *body) {
    emuru_strlcpy(d.toast_title, title, sizeof(d.toast_title));
    emuru_strlcpy(d.toast_body, body, sizeof(d.toast_body));
    d.toast_from = emuru_time_us();
    d.toast_until = d.toast_from + 4200000;
    d.dirty = 1;
}

static int load_image(const char *path, rl_image_info *out, uint8_t hot[8][2]) {
    return ui_image_read(path, out, hot, hot ? 16 : 0, 8192);
}

/* ---- the ledger ----------------------------------------------------------- */
static const struct { unsigned bit; char letter; const char *name; } authorities[] = {
    { SPAWN_FS_READ, 'r', "read" },   { SPAWN_FS_WRITE, 'w', "write" }, { SPAWN_LAUNCHER, 'x', "start" },
    { SPAWN_ARK, 'a', "ark" },        { SPAWN_TRACE, 't', "trace" },    { SPAWN_NET, 'n', "net" },
    { SPAWN_TOPICS, 'm', "topics" },  { SPAWN_GPU, 'g', "gpu" },        { SPAWN_INPUT, 'i', "input" },
};
#define AUTHORITIES 9
#define MAX_ROWS 64

static struct {
    emuru_process_info list[MAX_ROWS];
    char session[MAX_ROWS][24];
    float cpu[MAX_ROWS];                /* percent of one CPU over the last second */
    int count;
    uint64_t at;
    char agents[8][4][48];              /* name, state, sponsor, rest */
    int agent_count;
    char refused[16][120];              /* newest last */
    int refused_count;
    float load;
} ledger;

/* An agent's request for one more line of authority. Only the desktop can
 * draw over every window, so this question cannot be imitated by a program. */
static struct {
    int open;
    uint64_t since;
    char name[40], grant[256], reason[256], now[256];
    ui_rect allow, refuse;
} ask;

static void line_after(const char *text, const char *key, char *out, size_t size) {
    const char *at = strstr(text, key);
    out[0] = 0;
    if (!at) return;
    at += strlen(key);
    snprintf(out, size, "%.*s", (int)strcspn(at, "\n"), at);
}

static void ask_refresh(void) {
    static char reply[8192];
    for (int i = 0; i < ledger.agent_count; ++i) {
        if (!strstr(ledger.agents[i][3], "asking=1") || strcmp(ledger.agents[i][1], "active")) continue;
        if (emuru_ark_simple(ARK_AGENT_SHOW, 0, ledger.agents[i][0], "", reply, sizeof(reply)) < 0) continue;
        char grant[256];
        line_after(reply, "asks=", grant, sizeof(grant));
        if (!grant[0]) continue;
        if (ask.open && !strcmp(ask.name, ledger.agents[i][0]) && !strcmp(ask.grant, grant)) return;
        ask.open = 1;
        ask.since = emuru_time_us();
        snprintf(ask.name, sizeof(ask.name), "%s", ledger.agents[i][0]);
        snprintf(ask.grant, sizeof(ask.grant), "%s", grant);
        line_after(reply, "reason=", ask.reason, sizeof(ask.reason));
        /* What it already has of the same kind, to compare with. */
        char kind[128] = "\n";
        size_t words = strcspn(grant, " ");
        words += strspn(grant + words, " ");
        words += strcspn(grant + words, " ");
        snprintf(kind + 1, sizeof(kind) - 1, "%.*s", (int)(words < 120 ? words : 120), grant);
        const char *has = strstr(reply, kind);
        ask.now[0] = 0;
        if (has) snprintf(ask.now, sizeof(ask.now), "%.*s", (int)strcspn(has + 1, "\n"), has + 1);
        d.dirty = 1;
        return;
    }
    if (ask.open) { ask.open = 0; d.dirty = 1; }
}

#define LOAD_SAMPLES 120    /* a minute, at two readings a second */
static float load_history[LOAD_SAMPLES];

static void ledger_refresh(void) {
    static emuru_process_info next[MAX_ROWS];
    static char reply[16384];
    uint64_t now = emuru_time_us();
    int n = emuru_system_processes(next, MAX_ROWS);
    if (n < 0) return;
    float elapsed = (float)(now - ledger.at), cpu[MAX_ROWS];
    ledger.load = 0;
    for (int i = 0; i < n; ++i) {
        cpu[i] = 0;
        for (int j = 0; j < ledger.count; ++j)
            if (ledger.at && ledger.list[j].pid == next[i].pid && next[i].cpu_us > ledger.list[j].cpu_us)
                cpu[i] = 100.0f * (float)(next[i].cpu_us - ledger.list[j].cpu_us) / elapsed;
        ledger.load += cpu[i];
    }
    memmove(load_history, load_history + 1, sizeof(load_history) - sizeof(load_history[0]));
    load_history[LOAD_SAMPLES - 1] = ledger.load / (float)(d.sys.cpus ? d.sys.cpus : 1);
    memcpy(ledger.list, next, sizeof(next[0]) * (size_t)n);
    memcpy(ledger.cpu, cpu, sizeof(cpu));
    ledger.count = n;
    ledger.at = now;
    memset(ledger.session, 0, sizeof(ledger.session));
    if (emuru_ark_simple(ARK_PROCESSES, 0, "", "", reply, sizeof(reply)) >= 0) {
        for (char *line = strtok(reply, "\n"); line; line = strtok(0, "\n")) {
            char *end;
            unsigned long long pid = strtoull(line, &end, 10);
            if (*end != '\t') continue;
            size_t len = strcspn(++end, "\t");
            for (int i = 0; i < n; ++i)
                if (ledger.list[i].pid == pid) snprintf(ledger.session[i], sizeof(ledger.session[i]), "%.*s", (int)(len < 23 ? len : 23), end);
        }
    }
    ledger.agent_count = 0;
    if (emuru_ark_simple(ARK_AGENT_LIST, 0, "", "", reply, sizeof(reply)) >= 0) {
        for (char *line = strtok(reply, "\n"); line && ledger.agent_count < 8; line = strtok(0, "\n")) {
            if (!strchr(line, '\t')) continue;
            for (int f = 0; f < 4; ++f) {
                size_t len = f < 3 ? strcspn(line, "\t") : strlen(line);
                snprintf(ledger.agents[ledger.agent_count][f], 48, "%.*s", (int)(len < 47 ? len : 47), line);
                line += len;
                if (*line) ++line;
            }
            ledger.agent_count++;
        }
    }
    ledger.refused_count = 0;
    if (emuru_ark_simple(ARK_AUDIT, 120, "", "", reply, sizeof(reply)) >= 0) {
        for (char *line = strtok(reply, "\n"); line; line = strtok(0, "\n")) {
            if (!strstr(line, " DENY ")) continue;
            if (ledger.refused_count == 16) { memmove(ledger.refused[0], ledger.refused[1], sizeof(ledger.refused[0]) * 15); ledger.refused_count--; }
            snprintf(ledger.refused[ledger.refused_count++], sizeof(ledger.refused[0]), "%s", line);
        }
    }
}

static void ask_answer(int allow) {
    char reply[256];
    long r = emuru_ark_simple(ARK_AGENT_ANSWER, (uint64_t)allow, ask.name, ask.grant, reply, sizeof(reply));
    if (r < 0) toast("Not answered", reply);
    ask.open = 0;
    ledger_refresh();
    d.dirty = 1;
}

static unsigned held_by(uint64_t pid) {
    for (int i = 0; i < ledger.count; ++i) if (ledger.list[i].pid == pid) return ledger.list[i].held;
    return 0;
}

static void launch(int app) {
    if (app < 0 || app >= app_count) return;
    emuru_process process;
    long r = desk_launch(&apps[app], "", &process);
    emuru_log("ledger: launch %s -> %ld", apps[app].exec, r);
    if (r < 0) {
        char body[128];
        snprintf(body, sizeof(body), "%s: %s (%ld)", apps[app].command,
                 r == EMURU_EPERM ? "not permitted" : "out of processes or memory", r);
        toast("Not started", body);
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
    if (changed) { relayout(); ledger_refresh(); }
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
enum { E_APP, E_TILE, E_LOCK, E_POWER, E_REBOOT };
static int palette_entries(entry *out, int max) {
    int n = 0;
    for (int i = 0; i < APP_COUNT && n < max; ++i)
        out[n++] = (entry){ apps[i].name, apps[i].command, E_APP, i, apps[i].icon };
    if (n < max) out[n++] = (entry){ "Tile / float", "super+t", E_TILE, 0, ICON_GRID };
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

static void run_entry(const entry *e) {
    d.palette_open = 0;
    d.query[0] = 0;
    switch (e->kind) {
    case E_APP: launch(e->arg); break;
    case E_TILE:
        d.tiling = !d.tiling;
        toast(d.tiling ? "Tiling" : "Floating", d.tiling ? "Windows arrange themselves." : "Drag a title bar to move, an edge to resize.");
        relayout();
        break;
    case E_LOCK: d.lock.locked = 1; break;
    case E_POWER: case E_REBOOT: {
        char why[160];
        if (desk_power(e->kind == E_POWER ? DESK_POWER_OFF : DESK_POWER_REBOOT, why, sizeof(why)) < 0) toast("Power", why);
        break;
    }
    }
    d.dirty = 1;
}

/* ---- menus, settings, lock --------------------------------------------------- */
/* Standard pages (desktop, widgets, wallpaper, rice, power) come from desk;
 * Ledger adds only its window menu (ids below DESK_ID_BASE). */
enum { M_W_CLOSE = 500, M_W_ZOOM, M_W_FLOAT, M_W_WS = 510 };
static const desk_rice_info ledger_info = { "ledger", "Default", DESK_W_CLOCK | DESK_W_STATS, 0 };

static desk_style menu_style(void) {
    return (desk_style){ .bg = C_PAPER, .border = C_INK, .text = C_INK, .dim = C_DIM, .hover = 0xffdfe2dd,
                         .accent = C_INK, .shadow = 0, .radius = 0, .row_h = 28, .pad = 4,
                         .font = f_ui, .small = f_small, .icons = i16 };
}

static void apply_settings(void) {
    if (strcmp(d.wallpaper_path, d.settings.wallpaper)) {
        if (d.wallpaper.handle) { rl_destroy(d.wallpaper.handle); memset(&d.wallpaper, 0, sizeof(d.wallpaper)); }
        snprintf(d.wallpaper_path, sizeof(d.wallpaper_path), "%s", d.settings.wallpaper);
        if (d.wallpaper_path[0] && !desk_live_is(d.wallpaper_path) && load_image(d.wallpaper_path, &d.wallpaper, 0) < 0) memset(&d.wallpaper, 0, sizeof(d.wallpaper));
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

static void open_menu_page(int page, float x, float y) {
    desk_style st = menu_style();
    desk_menu_page(&d.menu, page, apps, app_count, &d.settings, &ledger_info);
    desk_menu_show(&d.menu, x, y, (float)d.width, (float)d.height, &st);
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
    if (id >= M_W_WS && id < M_W_WS + MAX_WS) {
        if (d.menu_window >= 0 && d.windows[d.menu_window].used) { focus(d.menu_window); send_to_workspace(id - M_W_WS); }
        return;
    }
    managed *w = d.menu_window >= 0 && d.windows[d.menu_window].used ? &d.windows[d.menu_window] : 0;
    switch (id) {
    case M_W_CLOSE: if (w) close_window(w); break;
    case M_W_ZOOM: if (w) toggle_zoom(w); break;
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
    if (!d.cursors.handle) { ui_fill(&d.g, (float)d.mouse_x, (float)d.mouse_y, 6, 6, C_INK); return; }
    float hx = d.hot[shape][0], hy = d.hot[shape][1];
    ui_image(&d.g, d.cursors.handle, (float)d.cursors.width, (float)d.cursors.height,
             (ui_rect){ shape * 32.0f, 0, 32, 32 },
             (ui_rect){ d.mouse_x - hx, d.mouse_y - hy, 32, 32 }, 0xffffffff);
}

static int workspace_has_windows(int ws) {
    for (int i = 0; i < MAX_WINDOWS; ++i) if (d.windows[i].used && d.windows[i].ws == ws) return 1;
    return 0;
}

static int ws_cell_x(int i) { return 76 + i * 26; }

/* Nine letters, one per authority; a dash where it holds nothing. */
static float mode_string(ui_gfx *g, float x, float y, float h, unsigned held, uint32_t ink, uint32_t faint) {
    float step = 9;
    for (int i = 0; i < AUTHORITIES; ++i) {
        char c[2] = { held & authorities[i].bit ? authorities[i].letter : '-', 0 };
        if (g) ui_text_box(g, f_mono, (ui_rect){ x + i * step, y, step + 1, h }, 0, held & authorities[i].bit ? ink : faint, c);
    }
    return step * AUTHORITIES;
}

static void label(ui_font *f, float x, float y, float w, int align, uint32_t c, const char *s) {
    ui_text_box(&d.g, f, (ui_rect){ x, y, w, 24 }, align, c, s);
}

/* A soft edge under anything that floats. The theme is square, where
 * ui_shadow draws nothing, so it is a few hairlines fading outwards. */
static void lift(float x, float y, float w, float h) {
    for (int i = 1; i <= 8; ++i)
        ui_border(&d.g, x - i, y - i + 3, w + i * 2, h + i * 2, 1, (uint32_t)((9 - i) * 3) << 24);
}

/* A sheet of paper on the wallpaper. */
static void card(float x, float y, float w, float h) {
    lift(x, y, w, h);
    ui_fill(&d.g, x, y, w, h, C_PAPER);
    ui_border(&d.g, x, y, w, h, 1, C_RULE);
}

/* The desktop's own picture: a pale sky and five ridges, drawn once into an
 * image, so each frame only copies it. */
static uint32_t mix(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0xff000000u;
    for (int sh = 0; sh <= 16; sh += 8) {
        float ca = (float)((a >> sh) & 0xff), cb = (float)((b >> sh) & 0xff);
        out |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << sh;
    }
    return out;
}

static rl_image_info hills;

static void draw_hills(void) {
    static const struct { float base, a, fa, pa, b, fb, pb; uint32_t top, foot; } ridge[] = {
        { 0.56f, 0.070f, 4.1f, 0.6f, 0.018f, 13.0f, 2.0f, 0xffb4c2bd, 0xffc9d0c8 },
        { 0.65f, 0.055f, 5.3f, 3.4f, 0.014f, 17.0f, 0.4f, 0xff98aca6, 0xffb6c2bb },
        { 0.73f, 0.060f, 3.6f, 5.1f, 0.012f, 19.0f, 4.2f, 0xff7b938e, 0xff9cada7 },
        { 0.82f, 0.040f, 6.0f, 1.7f, 0.010f, 23.0f, 1.1f, 0xff5f7975, 0xff7f948f },
        { 0.91f, 0.035f, 4.7f, 4.3f, 0.008f, 29.0f, 3.0f, 0xff475f5d, 0xff5a716e },
    };
    int w = (int)d.width, h = (int)d.height;
    if (rl_image_create((uint32_t)w, (uint32_t)h, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &hills)) {
        memset(&hills, 0, sizeof(hills));
        return;
    }
    uint32_t *pixels = hills.pixels;
    float sun_x = (float)w * 0.74f, sun_y = (float)h * 0.45f, sun_r = (float)h * 0.085f;
    for (int x = 0; x < w; ++x) {
        float u = (float)x / (float)w, crest[5];
        for (int k = 0; k < 5; ++k)
            crest[k] = (float)h * (ridge[k].base + ridge[k].a * sinf(u * ridge[k].fa + ridge[k].pa)
                                   + ridge[k].b * sinf(u * ridge[k].fb + ridge[k].pb));
        for (int y = 0; y < h; ++y) {
            uint32_t c = mix(0xffc4d0d1, 0xffece7d8, (float)y / ((float)h * 0.7f) > 1 ? 1 : (float)y / ((float)h * 0.7f));
            float dx = (float)x - sun_x, dy = (float)y - sun_y, r = sqrtf(dx * dx + dy * dy);
            if (r < sun_r + 1) c = mix(c, 0xfff6eeda, r < sun_r ? 1 : sun_r + 1 - r);
            for (int k = 0; k < 5; ++k) {
                float cover = (float)y + 1 - crest[k];
                if (cover <= 0) continue;
                float down = ((float)y - crest[k]) / ((float)h * 0.16f);
                c = mix(c, mix(ridge[k].top, ridge[k].foot, down < 0 ? 0 : down > 1 ? 1 : down), cover > 1 ? 1 : cover);
            }
            pixels[(size_t)y * (size_t)w + (size_t)x] = c;
        }
    }
    rl_upload(hills.handle, 0, 0, (uint32_t)w, (uint32_t)h);
}

/* Places on the empty desktop a click acts on, rebuilt each time it is drawn. */
enum { SPOT_APP, SPOT_ALL, SPOT_HIDE };
#define SPOTS 32
static struct { ui_rect r; int kind, app; } spot[SPOTS];
static int spot_count;
#define DOCK_H 100

static int mouse_in(ui_rect r) {
    return d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= r.y && d.mouse_y < r.y + r.h;
}

/* Returns 1 while the pointer is over it. */
static int add_spot(ui_rect r, int kind, int app) {
    if (spot_count < SPOTS) { spot[spot_count].r = r; spot[spot_count].kind = kind; spot[spot_count++].app = app; }
    return mouse_in(r) && !d.palette_open && !d.menu.open;
}

static void button(float x, float y, float w, const char *text, uint32_t icon, int primary, int kind, int app) {
    ui_rect r = { x, y, w, 40 };
    int over = add_spot(r, kind, app);
    ui_fill(&d.g, x, y, w, 40, C_INK);
    if (!primary) ui_fill(&d.g, x + 1, y + 1, w - 2, 38, over ? 0xffdfe2dd : C_PAPER);
    else if (over) ui_fill(&d.g, x, y, w, 40, 0xff3a403d);
    uint32_t ink = primary ? 0xffffffff : C_INK;
    ui_icon(&d.g, i16, icon, (ui_rect){ x + 10, y, 24, 40 }, ink);
    ui_text_box(&d.g, f_bold, (ui_rect){ x + 40, y, w - 46, 40 }, 0, ink, text);
}

static float draw_welcome(float x, float y, float w) {
    card(x, y, w, 132);
    label(f_big, x + 20, y + 10, w - 60, 0, C_INK, "Welcome to Emuru");
    label(f_ui, x + 20, y + 42, w - 60, 0, C_DIM, "Night Shift demonstrates four scripted agents and their permissions.");
    ui_rect hide = { x + w - 36, y + 8, 28, 28 };
    if (add_spot(hide, SPOT_HIDE, 0)) ui_fill(&d.g, hide.x, hide.y, hide.w, hide.h, C_HOVER);
    ui_icon(&d.g, i14, ICON_CLOSE, hide, C_INK);
    float bx = x + 20, by = y + 76;
    button(bx, by, 200, "Night Shift", ICON_PLAY, 1, SPOT_APP, app_by_command("night"));
    button(bx + 212, by, 170, "Paint", ICON_BRUSH, 0, SPOT_APP, app_by_command("paint"));
    button(bx + 394, by, 130, "Tiles", ICON_GAMES, 0, SPOT_APP, app_by_command("tiles"));
    button(bx + 536, by, 130, "All apps", ICON_APPS, 0, SPOT_ALL, 0);
    return y + 132 + 20;
}

static void draw_dock(void) {
    static const char *pinned[] = { "night", "terminal", "files", "notes", "paint", "tiles", "life",
                                    "orbit", "fractal", "calc", "settings" };
    int ids[12], n = 0;
    for (int i = 0; i < 11; ++i) {
        int a = app_by_command(pinned[i]);
        if (a >= 0) ids[n++] = a;
    }
    float cell = 92, w = (float)(n + 1) * cell + 16, x = floorf(((float)d.width - w) / 2), y = (float)d.height - DOCK_H + 6;
    card(x, y, w, 84);
    x += 8;
    for (int i = 0; i <= n; ++i, x += cell) {
        ui_rect r = { x, y + 6, cell, 72 };
        int over = add_spot(r, i < n ? SPOT_APP : SPOT_ALL, i < n ? ids[i] : 0);
        if (over) ui_fill(&d.g, r.x, r.y, r.w, r.h, C_INK);
        uint32_t ink = over ? 0xffffffff : C_INK;
        ui_icon(&d.g, i32, i < n ? apps[ids[i]].icon : ICON_APPS, (ui_rect){ r.x, r.y + 6, r.w, 40 }, ink);
        ui_text_box(&d.g, f_small, (ui_rect){ r.x, r.y + 46, r.w, 22 }, 1, ink, i < n ? apps[ids[i]].name : "All apps");
    }
}

static void draw_ledger(void) {
    ui_gfx *g = &d.g;
    float W = (float)d.width, H = (float)d.height;
    float x = 40, y = BAR_H + 32;
    const float col = 46, row = 24;
    const float pid_w = 44, name_w = 150, who_w = 110, cpu_w = 64;
    float grid = x + pid_w + name_w + who_w, right = grid + AUTHORITIES * col + cpu_w;
    char s[160];

    float foot = H - DOCK_H - 176, x2 = right + 40, w2 = W - 40 - x2;
    y = BAR_H + 24;
    if (!d.welcomed) y = draw_welcome(x - 16, y, right - x + 32);
    draw_dock();
    int rows = (int)((foot - 16 - y - 80) / row), shown = ledger.count < rows ? ledger.count : rows;
    card(x - 16, y, right - x + 32, 80 + (float)(shown < 5 ? 5 : shown) * row);
    y += 10;
    label(f_head, x, y, 400, 0, C_INK, "Task list");
    snprintf(s, sizeof(s), "%d programs", ledger.count);
    label(f_small, right - 420, y + 2, 420, 2, C_DIM, s);
    y += 40;
    label(f_small, x, y, pid_w, 0, C_DIM, "pid");
    label(f_small, x + pid_w, y, name_w, 0, C_DIM, "program");
    label(f_small, x + pid_w + name_w, y, who_w, 0, C_DIM, "user");
    for (int i = 0; i < AUTHORITIES; ++i) label(f_small, grid + i * col, y, col, 1, C_DIM, authorities[i].name);
    label(f_small, right - cpu_w, y, cpu_w, 2, C_DIM, "cpu %");
    y += 26;
    ui_fill(g, x, y, right - x, 1, C_INK);
    for (int k = 0; k < shown; ++k) {
        const emuru_process_info *p = &ledger.list[k];
        float ry = y + 1 + k * row;
        int over = d.mouse_y >= ry && d.mouse_y < ry + row && d.mouse_x >= x && d.mouse_x < right;
        if (over) ui_fill(g, x, ry, right - x, row, C_HOVER);
        snprintf(s, sizeof(s), "%llu", (unsigned long long)p->pid);
        label(f_mono, x, ry, pid_w, 0, C_DIM, s);
        label(f_mono, x + pid_w, ry, name_w - 8, 0, C_INK, p->name);
        label(f_mono, x + pid_w + name_w, ry, who_w - 8, 0, C_INK, ledger.session[k]);
        for (int i = 0; i < AUTHORITIES; ++i) {
            float cx = floorf(grid + i * col + col / 2 - 5), cy = ry + 7;
            if (p->held & authorities[i].bit) ui_fill(g, cx, cy, 11, 11, C_INK);
            else ui_border(g, cx, cy, 11, 11, 1, C_RULE);
        }
        snprintf(s, sizeof(s), "%.1f", ledger.cpu[k]);
        label(f_mono, right - cpu_w, ry, cpu_w, 2, ledger.cpu[k] < 0.05f ? C_DIM : C_INK, s);
        ui_fill(g, x, ry + row - 1, right - x, 1, 0x409da39f);
    }

    /* System: the last minute of processor load, and memory. */
    if (d.settings.widgets & DESK_W_STATS) {
    card(x - 16, foot, right - x + 32, 160);
    label(f_head, x, foot + 10, 200, 0, C_INK, "System");
    float gx = x, gy = foot + 46, gw = (right - x) * 0.62f, gh = 96, bar = gw / LOAD_SAMPLES;
    ui_fill(g, gx, gy + gh, gw, 1, C_INK);
    ui_fill(g, gx, gy + gh / 2, gw, 1, 0x409da39f);
    ui_fill(g, gx, gy, gw, 1, 0x409da39f);
    for (int i = 0; i < LOAD_SAMPLES; ++i) {
        float v = load_history[i] > 100 ? 100 : load_history[i];
        float bh = floorf(v / 100 * gh);
        if (bh > 0) ui_fill(g, floorf(gx + i * bar), gy + gh - bh, floorf(bar) > 1 ? floorf(bar) - 1 : 1, bh, C_DIM);
    }
    snprintf(s, sizeof(s), "cpu %.0f%%", load_history[LOAD_SAMPLES - 1]);
    label(f_small, gx + gw - 140, foot + 12, 140, 2, C_DIM, s);
    float mx = gx + gw + 32, mw = right - mx;
    uint64_t used = d.sys.memory_total - d.sys.memory_free;
    float part = d.sys.memory_total ? (float)used / (float)d.sys.memory_total : 0;
    label(f_small, mx, gy - 4, mw, 0, C_DIM, "memory");
    ui_fill(g, mx, gy + 26, mw, 10, 0xffdfe2dd);
    ui_fill(g, mx, gy + 26, floorf(mw * part), 10, C_INK);
    snprintf(s, sizeof(s), "%llu of %llu MiB", (unsigned long long)(used >> 20), (unsigned long long)(d.sys.memory_total >> 20));
    label(f_mono, mx, gy + 42, mw, 0, C_INK, s);
    snprintf(s, sizeof(s), "%u processor%s", (unsigned)d.sys.cpus, d.sys.cpus == 1 ? "" : "s");
    label(f_mono, mx, gy + 68, mw, 0, C_DIM, s);
    }

    if (w2 > 280) {
        /* Clock. */
        time_t t = time(0);
        struct tm *tm = localtime(&t);
        if (d.settings.widgets & DESK_W_CLOCK) {
        card(x2 - 16, foot, w2 + 32, 160);
        strftime(s, sizeof(s), "%H:%M", tm);
        ui_text_box(g, f_clock, (ui_rect){ x2, foot + 20, w2, 80 }, 1, C_INK, s);
        strftime(s, sizeof(s), "%A %d %B", tm);
        ui_text_box(g, f_ui, (ui_rect){ x2, foot + 108, w2, 28 }, 1, C_DIM, s);
        }

        float y2 = BAR_H + 24;
        card(x2 - 16, y2, w2 + 32, foot - 16 - y2);
        y2 += 10;
        label(f_head, x2, y2, w2, 0, C_INK, "Agents");
        y2 += 40;
        label(f_small, x2 + 22, y2, 120, 0, C_DIM, "agent");
        label(f_small, x2 + w2 * 0.36f, y2, 120, 0, C_DIM, "state");
        label(f_small, x2 + w2 * 0.64f, y2, w2 * 0.36f, 2, C_DIM, "owner");
        y2 += 26;
        ui_fill(g, x2, y2, w2, 1, C_INK);
        if (!ledger.agent_count) { label(f_ui, x2, y2 + 6, w2, 0, C_DIM, "No agents"); y2 += row + 8; }
        for (int i = 0; i < ledger.agent_count; ++i, y2 += row) {
            int live = !strcmp(ledger.agents[i][1], "active");
            float ry = y2 + 1;
            if (live) ui_fill(g, x2, ry + 7, 11, 11, C_INK); else ui_border(g, x2, ry + 7, 11, 11, 1, C_RULE);
            label(f_mono, x2 + 22, ry, w2 * 0.3f, 0, C_INK, ledger.agents[i][0]);
            label(f_mono, x2 + w2 * 0.36f, ry, w2 * 0.28f, 0, live ? C_INK : C_REFUSED, ledger.agents[i][1]);
            label(f_mono, x2 + w2 * 0.64f, ry, w2 * 0.36f, 2, C_DIM, ledger.agents[i][2]);
        }
        y2 += 32;
        label(f_head, x2, y2, w2, 0, C_INK, "Blocked requests");
        y2 += 34;
        ui_fill(g, x2, y2, w2, 1, C_INK);
        y2 += 1;
        if (!ledger.refused_count) label(f_ui, x2, y2 + 6, w2, 0, C_DIM, "None");
        int fit = (int)((foot - 24 - y2) / row), first = ledger.refused_count > fit ? ledger.refused_count - fit : 0;
        ui_clip_push(g, x2, y2, w2, foot - 24 - y2);
        for (int i = ledger.refused_count - 1; i >= first && y2 < foot - 24 - row; --i, y2 += row) {
            const char *line = ledger.refused[i];
            while (*line == ' ') ++line;
            const char *deny = strstr(line, " DENY ");
            if (!deny) continue;
            snprintf(s, sizeof(s), "%.*s", (int)(deny - line), line);
            label(f_mono, x2, y2, 84, 0, C_DIM, s);
            for (deny += 6; *deny == ' '; ++deny) {}
            ui_text(g, f_mono, x2 + 92, y2 + 12 - (f_mono->ascent + f_mono->descent) / 2.0f, C_REFUSED, deny);
        }
        ui_clip_pop(g);
    }

}

static void draw_background(void) {
    spot_count = 0;
    if (d.wallpaper.handle) {
        ui_image(&d.g, d.wallpaper.handle, (float)d.wallpaper.width, (float)d.wallpaper.height,
                 (ui_rect){ 0, 0, (float)d.wallpaper.width, (float)d.wallpaper.height },
                 (ui_rect){ 0, BAR_H, (float)d.width, (float)(d.height - BAR_H) }, 0xffffffff);
        if (!workspace_has_windows(d.ws)) draw_dock();
        return;
    }
    if (hills.handle)
        ui_image(&d.g, hills.handle, (float)hills.width, (float)hills.height,
                 (ui_rect){ 0, BAR_H, (float)d.width, (float)(d.height - BAR_H) },
                 (ui_rect){ 0, BAR_H, (float)d.width, (float)(d.height - BAR_H) }, 0xffffffff);
    for (int i = 0; i < MAX_WINDOWS; ++i)
        if (visible(&d.windows[i]) && d.tiling && !d.windows[i].small) return;
    draw_ledger();
}

static void draw_windows(void) {
    ui_gfx *g = &d.g;
    int hover_hit = HIT_NONE, hover = window_at(d.mouse_x, d.mouse_y, &hover_hit);
    for (int pass = 0; pass < 2; ++pass) {
        for (int k = 0; k < d.count; ++k) {
            int index = d.order[k];
            managed *w = &d.windows[index];
            if (!visible(w) || is_float_layer(w) != pass) continue;
            int active = index == d.focused, fx, fy, fw, fh;
            frame_rect(w, &fx, &fy, &fw, &fh);
            if (decorated(w)) {
                uint32_t face = active ? C_INK : C_PAPER, ink = active ? 0xffffffff : C_INK;
                uint32_t dim = active ? 0xffa9b0ac : C_DIM, faint = active ? 0xff69706d : C_RULE;
                float ty = (float)fy + BORDER, right = (float)(fx + fw - BORDER);
                lift((float)fx, (float)fy, (float)fw, (float)fh);
                ui_fill(g, fx, fy, fw, fh, C_INK);
                ui_fill(g, fx + BORDER, ty, fw - BORDER * 2, TITLE_H - 1, face);
                const char *name = w->app >= 0 ? apps[w->app].name : w->title[0] ? w->title : "Program";
                float tx = fx + 10;
                ui_text_box(g, f_bold, (ui_rect){ tx, ty, 240, TITLE_H - 1 }, 0, ink, name);
                tx += ui_text_width(f_bold, name) + 10;
                float close_x = right - CAPTION_W, max_x = close_x - (resizable(w) ? CAPTION_W : 0);
                float mode_x = max_x - 12 - AUTHORITIES * 9;
                if (mode_x > tx) {
                    mode_string(g, mode_x, ty, TITLE_H - 1, held_by(w->owner), ink, faint);
                    char id[32];
                    snprintf(id, sizeof(id), "%llu", (unsigned long long)w->owner);
                    float id_w = ui_text_width(f_mono, id);
                    ui_text_box(g, f_mono, (ui_rect){ mode_x - id_w - 14, ty, id_w + 1, TITLE_H - 1 }, 0, dim, id);
                    if (w->app >= 0 && w->title[0] && strcmp(w->title, name)) {
                        /* Apps end their titles with their own name; once is enough. */
                        char title[64];
                        snprintf(title, sizeof(title), "%s", w->title);
                        size_t n = strlen(title), own = strlen(name);
                        if (n > own + 3 && !strcmp(title + n - own, name) && !strncmp(title + n - own - 3, " - ", 3))
                            title[n - own - 3] = 0;
                        ui_clip_push(g, tx, ty, mode_x - id_w - 28 - tx, TITLE_H - 1);
                        ui_text_box(g, f_ui, (ui_rect){ tx, ty, 2000, TITLE_H - 1 }, 0, dim, title);
                        ui_clip_pop(g);
                    }
                }
                int on_close = hover == index && hover_hit == HIT_CLOSE, on_max = hover == index && hover_hit == HIT_MAX;
                if (on_close) ui_fill(g, close_x, ty, CAPTION_W, TITLE_H - 1, active ? 0xff3a403d : C_HOVER);
                if (on_max) ui_fill(g, max_x, ty, CAPTION_W, TITLE_H - 1, active ? 0xff3a403d : C_HOVER);
                ui_icon(g, i14, ICON_CLOSE, (ui_rect){ close_x, ty, CAPTION_W, TITLE_H - 1 }, ink);
                if (resizable(w)) ui_border(g, max_x + 11, ty + 8, 11, 11, 1, ink);
            }
            ui_fill(g, w->x, w->y, w->w, w->h, C_PAPER);
            if (w->image && w->content_w && w->content_h) {
                uint32_t cw = w->content_w < (uint32_t)w->w ? w->content_w : (uint32_t)w->w;
                uint32_t ch = w->content_h < (uint32_t)w->h ? w->content_h : (uint32_t)w->h;
                float iw = (float)(w->image_w ? w->image_w : cw), ih = (float)(w->image_h ? w->image_h : ch);
                ui_image(g, w->image, iw, ih, (ui_rect){ 0, 0, (float)cw, (float)ch },
                         (ui_rect){ (float)w->x, (float)w->y, (float)cw, (float)ch }, 0xffffffff);
            }
        }
    }
}

/* Lays text out right to left. Returns the new right edge. */
static float bar_text_left(ui_gfx *g, float right, ui_font *f, uint32_t c, const char *s) {
    float w = ui_text_width(f, s);
    ui_text_box(g, f, (ui_rect){ right - w, 0, w + 1, BAR_H - 1 }, 0, c, s);
    return right - w;
}

static void draw_bar(void) {
    ui_gfx *g = &d.g;
    float W = (float)d.width;
    const float full = BAR_H - 1;
    ui_fill(g, 0, 0, W, BAR_H, C_FIELD);
    ui_fill(g, 0, full, W, 1, C_INK);
    d.hover_bar = 0;
    if (d.mouse_y < BAR_H && !d.palette_open) {
        if (d.mouse_x < 68) d.hover_bar = 1;
        for (int i = 0; i < ws_count(); ++i)
            if (d.mouse_x >= ws_cell_x(i) && d.mouse_x < ws_cell_x(i) + 26) d.hover_bar = 2 + i;
        if (d.mouse_x >= ws_cell_x(ws_count()) && d.mouse_x < ws_cell_x(ws_count()) + 76) d.hover_bar = 20;
        if (d.mouse_x >= ws_cell_x(ws_count()) + 80 && d.mouse_x < ws_cell_x(ws_count()) + 164) d.hover_bar = 23;
        if (d.power_x > 0 && d.mouse_x >= d.power_x) d.hover_bar = 21;
        if (d.mouse_x >= d.clock_x0 && d.mouse_x < d.clock_x1) d.hover_bar = 22;
    }
    if (d.hover_bar == 1 || d.palette_open) ui_fill(g, 0, 0, 68, full, C_HOVER);
    ui_text_box(g, f_bold, (ui_rect){ 12, 0, 56, full }, 0, C_INK, "Emuru");
    for (int i = 0; i < ws_count(); ++i) {
        float x = (float)ws_cell_x(i);
        int current = i == d.ws, used = workspace_has_windows(i);
        if (current) ui_fill(g, x, 0, 26, full, C_INK);
        else if (d.hover_bar == 2 + i) ui_fill(g, x, 0, 26, full, C_HOVER);
        char number[2] = { (char)('1' + i), 0 };
        ui_text_box(g, used || current ? f_bold : f_ui, (ui_rect){ x, 0, 26, full }, 1, current ? 0xffffffff : used ? C_INK : C_DIM, number);
    }
    float mode_x = (float)ws_cell_x(ws_count());
    if (d.hover_bar == 20) ui_fill(g, mode_x, 0, 76, full, C_HOVER);
    ui_text_box(g, f_ui, (ui_rect){ mode_x, 0, 76, full }, 1, C_DIM, d.tiling ? "Tiling" : "Floating");

    float ax = mode_x + 80;
    ui_fill(g, ax, 4, 84, full - 8, C_INK);
    if (d.hover_bar == 23) ui_fill(g, ax, 4, 84, full - 8, 0xff3a403d);
    ui_icon(g, i14, ICON_APPS, (ui_rect){ ax + 8, 0, 20, full }, 0xffffffff);
    ui_text_box(g, f_bold, (ui_rect){ ax + 34, 0, 48, full }, 0, 0xffffffff, "Apps");
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char s[64];
    float r = W - 12;
    const char *who = desk_user();
    float who_w = ui_text_width(f_ui, who) + 24;
    d.power_x = W - who_w;
    if (d.hover_bar == 21) ui_fill(g, d.power_x, 0, who_w, full, C_HOVER);
    r = bar_text_left(g, r, f_ui, C_INK, who) - 24;
    d.clock_x1 = r + 12;
    strftime(s, sizeof(s), "%a %d %b  %H:%M", tm);
    d.clock_x0 = r - ui_text_width(f_mono, s) - 12;
    if (d.hover_bar == 22) ui_fill(g, d.clock_x0, 0, d.clock_x1 - d.clock_x0, full, C_HOVER);
    r = bar_text_left(g, r, f_mono, C_INK, s) - 28;
    uint64_t used_mb = (d.sys.memory_total - d.sys.memory_free) >> 20;
    snprintf(s, sizeof(s), "%llu MiB", (unsigned long long)used_mb);
    r = bar_text_left(g, r, f_mono, C_INK, s) - 8;
    r = bar_text_left(g, r, f_ui, C_DIM, "memory") - 24;
    snprintf(s, sizeof(s), "%.0f%%", ledger.load / (float)(d.sys.cpus ? d.sys.cpus : 1));
    r = bar_text_left(g, r, f_mono, C_INK, s) - 8;
    r = bar_text_left(g, r, f_ui, C_DIM, "cpu") - 24;
    int live = 0;
    for (int i = 0; i < ledger.agent_count; ++i) live += !strcmp(ledger.agents[i][1], "active");
    if (live) {
        snprintf(s, sizeof(s), "%d agent%s running", live, live == 1 ? "" : "s");
        bar_text_left(g, r, f_bold, C_INK, s);
    }
}

/* The launcher: everything as a tile, narrowed by typing. */
#define PAL_COLS 6
#define PAL_ROWS 5
#define PAL_TW 124
#define PAL_TH 88
#define PAL_W (PAL_COLS * PAL_TW + 16)

static void palette_origin(float *x, float *y) {
    *x = floorf(((float)d.width - PAL_W) / 2);
    *y = floorf((float)d.height * 0.11f);
}

/* Keeps the selection on screen; returns how many rows show. */
static int palette_view(int m) {
    if (d.palette_sel >= m) d.palette_sel = m ? m - 1 : 0;
    int rows = (m + PAL_COLS - 1) / PAL_COLS, row = d.palette_sel / PAL_COLS;
    if (row < d.palette_top) d.palette_top = row;
    if (row >= d.palette_top + PAL_ROWS) d.palette_top = row - PAL_ROWS + 1;
    if (d.palette_top > rows - PAL_ROWS) d.palette_top = rows > PAL_ROWS ? rows - PAL_ROWS : 0;
    if (d.palette_top < 0) d.palette_top = 0;
    return rows > PAL_ROWS ? PAL_ROWS : rows ? rows : 1;
}

/* The entry under the pointer, or -1. */
static int palette_at(int m) {
    float x, y;
    palette_origin(&x, &y);
    int rows = palette_view(m);
    float gx = (float)d.mouse_x - x - 8, gy = (float)d.mouse_y - y - 60;
    if (gx < 0 || gy < 0 || gx >= PAL_COLS * PAL_TW || gy >= (float)(rows * PAL_TH)) return -1;
    int at = (d.palette_top + (int)gy / PAL_TH) * PAL_COLS + (int)gx / PAL_TW;
    return at < m ? at : -1;
}

static int palette_inside(int m) {
    float x, y;
    palette_origin(&x, &y);
    int rows = palette_view(m);
    return d.mouse_x >= x && d.mouse_x < x + PAL_W && d.mouse_y >= y && d.mouse_y < y + 68 + rows * PAL_TH + 44;
}

static void draw_palette(void) {
    if (!d.palette_open) return;
    ui_gfx *g = &d.g;
    float x, y, pw = PAL_W;
    palette_origin(&x, &y);
    entry all[48], shown[48];
    int n = palette_entries(all, 48), m = palette_filter(all, n, shown), rows = palette_view(m);
    float ph = 68 + (float)rows * PAL_TH + 44;
    lift(x - 2, y - 2, pw + 4, ph + 4);
    ui_fill(g, x - 2, y - 2, pw + 4, ph + 4, C_INK);
    ui_fill(g, x, y, pw, ph, C_PAPER);
    ui_text_box(g, f_big, (ui_rect){ x + 20, y, pw - 40, 52 }, 0, d.query[0] ? C_INK : C_DIM,
                d.query[0] ? d.query : "Search apps");
    ui_fill(g, x + 20 + (d.query[0] ? ui_text_width(f_big, d.query) + 2 : -5), y + 14, 2, 25, C_INK);
    ui_fill(g, x, y + 52, pw, 1, C_INK);
    for (int i = d.palette_top * PAL_COLS; i < m && i < (d.palette_top + rows) * PAL_COLS; ++i) {
        int k = i - d.palette_top * PAL_COLS, sel = i == d.palette_sel;
        float tx = x + 8 + (float)(k % PAL_COLS * PAL_TW), ty = y + 60 + (float)(k / PAL_COLS * PAL_TH);
        if (sel) ui_fill(g, tx + 2, ty + 2, PAL_TW - 4, PAL_TH - 4, C_INK);
        uint32_t ink = sel ? 0xffffffff : C_INK;
        ui_icon(g, i32, shown[i].icon, (ui_rect){ tx, ty + 8, PAL_TW, 42 }, ink);
        ui_text_box(g, f_small, (ui_rect){ tx, ty + 54, PAL_TW, 24 }, 1, ink, shown[i].label);
    }
    if (!m) {
        char none[96];
        snprintf(none, sizeof(none), "No results for \"%s\"", d.query);
        ui_text_box(g, f_ui, (ui_rect){ x + 20, y + 80, pw - 40, 36 }, 0, C_DIM, none);
    }
    /* What the chosen one is, and what it will be given if you start it. */
    float fy = y + ph - 40;
    ui_fill(g, x, fy - 4, pw, 1, C_RULE);
    if (m && shown[d.palette_sel].kind == E_APP) {
        const desk_app *a = &apps[shown[d.palette_sel].arg];
        ui_text_box(g, f_ui, (ui_rect){ x + 20, fy, pw - 250, 36 }, 0, C_DIM, a->description);
        ui_text_box(g, f_small, (ui_rect){ x + pw - 230, fy, 110, 36 }, 2, C_DIM, "permissions");
        mode_string(g, x + pw - 16 - AUTHORITIES * 9, fy, 36, a->grants, C_INK, C_RULE);
    } else if (m) {
        ui_text_box(g, f_mono, (ui_rect){ x + 20, fy, pw - 40, 36 }, 0, C_DIM, shown[d.palette_sel].hint);
    }
}

/* Breaks monospaced text into lines of `columns`, at spaces and commas. */
static float wrapped(float x, float y, int columns, uint32_t ink, const char *s) {
    while (*s) {
        size_t left = strlen(s), n = left;
        if (n > (size_t)columns) {
            n = (size_t)columns;
            while (n > 20 && s[n - 1] != ' ' && s[n - 1] != ',') --n;
        }
        ui_text_n(&d.g, f_mono, x, y, ink, s, n);
        s += n;
        y += 20;
    }
    return y;
}

static void draw_ask(void) {
    if (!ask.open) return;
    ui_gfx *g = &d.g;
    float w = 560, x = floorf(((float)d.width - w) * 0.45f), in = x + 24, iw = w - 48;
    int columns = (int)(iw / ui_text_width(f_mono, "0"));
    int now_lines = ask.now[0] ? ((int)strlen(ask.now) - 1) / (columns - 12) + 1 : 1;
    int ask_lines = ((int)strlen(ask.grant) - 1) / (columns - 12) + 1;
    float h = 250 + (float)(now_lines + ask_lines) * 20, y = (float)d.height - h - 16;
    lift(x - 3, y - 3, w + 6, h + 6);
    ui_fill(g, x - 3, y - 3, w + 6, h + 6, C_INK);
    ui_fill(g, x, y, w, h, C_PAPER);
    char s[320];
    snprintf(s, sizeof(s), "Permission request: %s", ask.name);
    ui_text(g, f_head, in, y + 20, C_INK, s);
    float ly = y + 62;
    ui_text(g, f_ui, in, ly, C_DIM, "Current");
    ly = wrapped(in, ly + 22, columns, C_DIM, ask.now[0] ? ask.now : "None") + 10;
    ui_text(g, f_ui, in, ly, C_DIM, "Requested");
    ly = wrapped(in, ly + 22, columns, C_INK, ask.grant) + 10;
    snprintf(s, sizeof(s), "Reason: %s", ask.reason);
    ui_clip_push(g, in, ly, iw, 24);
    ui_text(g, f_ui, in, ly, C_INK, s);
    ui_clip_pop(g);
    ask.refuse = (ui_rect){ x + w - 24 - 120, y + h - 56, 120, 34 };
    ask.allow = (ui_rect){ ask.refuse.x - 132, ask.refuse.y, 120, 34 };
    int over_a = d.mouse_x >= ask.allow.x && d.mouse_x < ask.allow.x + 120 && d.mouse_y >= ask.allow.y && d.mouse_y < ask.allow.y + 34;
    int over_r = d.mouse_x >= ask.refuse.x && d.mouse_x < ask.refuse.x + 120 && d.mouse_y >= ask.refuse.y && d.mouse_y < ask.refuse.y + 34;
    ui_fill(g, ask.allow.x, ask.allow.y, 120, 34, C_INK);
    ui_fill(g, ask.allow.x + 1, ask.allow.y + 1, 118, 32, over_a ? C_INK : C_PAPER);
    ui_text_box(g, f_bold, ask.allow, 1, over_a ? 0xffffffff : C_INK, "Allow");
    ui_fill(g, ask.refuse.x, ask.refuse.y, 120, 34, over_r ? C_REFUSED : C_INK);
    ui_text_box(g, f_bold, ask.refuse, 1, 0xffffffff, "Refuse");
    ui_text_box(g, f_small, (ui_rect){ in, ask.allow.y - 34, iw, 28 }, 0, C_DIM, "Allow adds only the requested permission.");
}

/* Returns 1 when the question took the click. Clicks in the first half second
 * were aimed at whatever was there before. */
static int ask_press(void) {
    if (!ask.open) return 0;
    if (emuru_time_us() - ask.since < 500000) return 1;
    for (int allow = 0; allow < 2; ++allow) {
        ui_rect r = allow ? ask.allow : ask.refuse;
        if (d.mouse_x >= r.x && d.mouse_x < r.x + r.w && d.mouse_y >= r.y && d.mouse_y < r.y + r.h) { ask_answer(allow); return 1; }
    }
    return 0;
}

static void draw_toast(uint64_t now) {
    if (now >= d.toast_until) return;
    ui_gfx *g = &d.g;
    float wt = ui_text_width(f_bold, d.toast_title), wb = ui_text_width(f_ui, d.toast_body);
    float w = fminf(fmaxf(fmaxf(wt, wb) + 28, 260), 640), x = (float)d.width - w - 12, y = BAR_H + 10;
    lift(x, y, w, 56);
    ui_fill(g, x, y, w, 56, C_INK);
    ui_fill(g, x + 1, y + 1, w - 2, 54, C_PAPER);
    ui_text_box(g, f_bold, (ui_rect){ x + 14, y + 6, w - 28, 22 }, 0, C_INK, d.toast_title);
    ui_text_box(g, f_ui, (ui_rect){ x + 14, y + 27, w - 28, 22 }, 0, C_DIM, d.toast_body);
}

static void render(void) {
    uint64_t now = emuru_time_us();
    ui_gfx *g = &d.g;
    /* A screenshot renders this frame offscreen instead of presenting it. */
    rl_image capture_target = d.capture_pending ? desk_capture_target(d.width, d.height) : 0;
    d.capture_pending = 0;
    ui_gfx_begin(g, capture_target ? capture_target : d.display, d.width, d.height, 1, C_FIELD);
    draw_background();
    draw_windows();
    draw_bar();
    draw_palette();
    draw_toast(now);
    draw_ask();
    desk_style st = menu_style();
    desk_menu_draw(g, &d.menu, d.mouse_x, d.mouse_y, &st);
    if (d.lock.locked) {
        st.bg = C_FIELD;
        if (hills.handle) {     /* the picture, and a sheet behind the password */
            ui_image(g, hills.handle, (float)hills.width, (float)hills.height,
                     (ui_rect){ 0, 0, (float)d.width, (float)d.height },
                     (ui_rect){ 0, 0, (float)d.width, (float)d.height }, 0xffffffff);
            card(floorf((float)d.width / 2 - 190), floorf((float)d.height * 0.58f - 92), 380, 172);
            st.backdrop = 1;
        }
        desk_lock_draw(g, &d.lock, (float)d.width, (float)d.height, &st, f_clock, now);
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
    if (ask_press()) return;
    if (d.menu.open) {
        int id = desk_menu_click(&d.menu, d.mouse_x, d.mouse_y);
        if (id >= 0) menu_choose(id);
        d.dirty = 1;
        return;
    }
    if (d.palette_open) {
        entry all[48], shown[48];
        int m = palette_filter(all, palette_entries(all, 48), shown);
        int at = palette_at(m);
        if (at >= 0) run_entry(&shown[at]);
        else if (!palette_inside(m)) d.palette_open = 0;
        d.dirty = 1;
        return;
    }
    if (d.mouse_y < BAR_H) {
        if (d.mouse_x < 68) { open_palette(); return; }
        if (d.power_x > 0 && d.mouse_x >= d.power_x) { open_menu_page(DESK_PAGE_POWER, d.power_x, BAR_H + 4); return; }
        if (d.mouse_x >= d.clock_x0 && d.mouse_x < d.clock_x1) { launch(app_by_command("calendar")); return; }
        for (int i = 0; i < ws_count(); ++i)
            if (d.mouse_x >= ws_cell_x(i) && d.mouse_x < ws_cell_x(i) + 26) { switch_workspace(i); return; }
        if (d.mouse_x >= ws_cell_x(ws_count()) && d.mouse_x < ws_cell_x(ws_count()) + 76) {
            d.tiling = !d.tiling;
            relayout();
        }
        if (d.mouse_x >= ws_cell_x(ws_count()) + 80 && d.mouse_x < ws_cell_x(ws_count()) + 164) open_palette();
        return;
    }
    int hit;
    int index = window_at(d.mouse_x, d.mouse_y, &hit);
    if (index < 0)
        for (int i = 0; i < spot_count; ++i) {
            if (!mouse_in(spot[i].r)) continue;
            if (spot[i].kind == SPOT_APP) launch(spot[i].app);
            else if (spot[i].kind == SPOT_ALL) open_palette();
            else d.welcomed = 1;
            d.dirty = 1;
            return;
        }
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
        entry all[48], shown[48];
        int m = palette_filter(all, palette_entries(all, 48), shown);
        int at = palette_at(m);
        if (at >= 0) d.palette_sel = at;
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
    /* Print Screen (or Super+Shift+S) saves a screenshot; never while locked. */
    if (pressed && !d.lock.locked &&
        (code == 99 || ((e->modifiers & EMURU_MOD_META) && (e->modifiers & EMURU_MOD_SHIFT) && code == 31))) {
        d.capture_pending = 1;
        d.dirty = 1;
        return;
    }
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
        else if (desk_query_edit(d.query, sizeof(d.query), code, e->modifiers)) d.palette_sel = 0;
        else if (code == EMURU_KEY_RIGHT || code == EMURU_KEY_TAB) { if (m) d.palette_sel = (d.palette_sel + 1) % m; }
        else if (code == EMURU_KEY_LEFT) { if (m) d.palette_sel = (d.palette_sel + m - 1) % m; }
        else if (code == EMURU_KEY_DOWN) { if (d.palette_sel + PAL_COLS < m) d.palette_sel += PAL_COLS; }
        else if (code == EMURU_KEY_UP) { if (d.palette_sel >= PAL_COLS) d.palette_sel -= PAL_COLS; }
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
            launch(app_by_command("terminal"));
        } else if (code == 20) {                            /* T */
            d.tiling = !d.tiling;
            toast(d.tiling ? "Tiling" : "Floating", d.tiling ? "Windows arrange themselves." : "Drag a title bar to move, an edge to resize.");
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
        d.palette_sel += delta > 0 ? -PAL_COLS : PAL_COLS;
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
        printf("ledger: no Rayleigh device\n");
        return 1;
    }
    d.backend = (int)info.backend;
    int acquired = 0;
    for (int attempt = 0; attempt < 60 && !acquired; ++attempt) {
        if (!rl_display_acquire(&d.display, &d.width, &d.height) && !emuru_compositor_claim()) acquired = 1;
        else emuru_sleep_us(100000);
    }
    if (!acquired) { printf("ledger: display busy\n"); return 1; }
    ui_gfx_init(&d.g);
    ui_theme_remap(0);              /* the desktop uses literal colours */
    f_ui = ui_font_get("ui", 15);
    f_bold = ui_font_get("ui-bold", 15);
    f_small = ui_font_get("ui", 14);
    f_big = ui_font_get("ui", 22);
    f_head = ui_font_get("ui-bold", 20);
    f_mono = ui_font_get("mono", 14);
    f_clock = ui_font_get("mono", 64);
    i14 = ui_font_get("icons", 16);
    i16 = ui_font_get("icons", 20);
    i32 = ui_font_get("icons", 32);
    app_count = desk_apps_load(apps, DESK_MAX_APPS);
    desk_settings_load(&d.settings, LEDGER_WIDGETS);
    d.cursor_dark = -1;
    apply_settings();
    draw_hills();
    d.mouse_x = (int)d.width / 2;
    d.mouse_y = (int)d.height / 2;
    emuru_system_query(&d.sys);
    printf("EMURU: desktop online %ux%u backend=%u rice=ledger\n", d.width, d.height, info.backend);
    ledger_refresh();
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
                        open_menu_page(DESK_PAGE_MAIN, (float)d.mouse_x, (float)d.mouse_y);
                    else if (e->value && d.mouse_y < BAR_H)
                        open_menu_page(DESK_PAGE_POWER, (float)d.mouse_x, BAR_H + 4);
                }
                break;
            case EMURU_INPUT_WHEEL: wheel(e->value); break;
            case EMURU_INPUT_KEY: if (d.lock.locked || !desk_session_key(e->code, e->modifiers, e->value)) key(e); break;
            }
            d.dirty = 1;
        }
        sync_windows();
        sync_visibility();
        uint64_t now = emuru_time_us();
        if (now - last_reap > 500000) { reap_children(); last_reap = now; }
        if (desk_settings_poll(&d.settings, LEDGER_WIDGETS, now)) apply_settings();
        desk_note note;
        if (desk_notify_poll(&note, now >= d.toast_until, now)) toast(note.title[0] ? note.title : note.app, note.body);
        if (desk_capture_requested(now)) { d.capture_pending = 1; d.dirty = 1; }
        if (now - last_clock > 500000) {
            last_clock = now;
            emuru_system_query(&d.sys);
            ledger_refresh();
            ask_refresh();
            d.dirty = 1;
        }
        if (d.dirty && now - last_paint >= 8000) {
            last_paint = now;
            d.dirty = 0;
            render();
        }
    }
}
