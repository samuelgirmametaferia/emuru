/* Authority — a capability X-ray of the running system.
 *
 * Emuru has no root user and no ambient privilege. Every process holds only
 * the capabilities it was handed at spawn, and anything privileged is a
 * request to the ark authority broker, which decides each one on its own
 * merits. The rule for acting on another process is containment: a process
 * may act on what it created, directly or transitively, and on nothing else.
 *
 * This app makes that model visible on one screen:
 *   - the live process tree, drawn as containment (who created whom);
 *   - the broker's verdict for every process, asked of ark itself
 *     ("inspect process <pid>"), never inferred locally;
 *   - the capabilities this very app was granted;
 *   - a Terminate button that goes through ark and shows its decision, and a
 *     zero-grant worker you can spawn to see the approve path;
 *   - memory / storage / journal gauges.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/ark.h>
#include <math.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include "kit.h"

#define MAXP 96
#define HEAD_H 72
#define FOOT_H 34
#define ROW_H 30
#define INDENT 22
#define SIDE_W 380
#define SCROLL_W 12
#define MAX_WORKERS 6
#define LOG_N 6

enum { V_UNKNOWN, V_SELF, V_CONTAINED, V_OUTSIDE };

static ui_app app;
static emuru_process_info procs[MAXP];
static int nproc;
static int verdict[MAXP];
static char verdict_text[MAXP][160];
static int order[MAXP], depth[MAXP];
static uint32_t more_mask[MAXP];      /* bit d: an ancestor at depth d has later siblings */
static int last_child[MAXP];
static int nrows;
static uint64_t self_pid, selected_pid;
static int have_ark;
static emuru_system_info sys;
static emuru_storage_info storage;
static emuru_cpu_info cpu;
static int have_storage, have_cpu;
static uint64_t last_sample;
static float scroll_y;

static emuru_process workers[MAX_WORKERS];
static int nworkers;

typedef struct { char request[48]; char reply[200]; int approved; } log_entry;
static log_entry broker_log[LOG_N];
static int log_count;
static char decision[220];
static int decision_ok;              /* 0 denied, 1 approved, 2 informational */
static uint64_t decision_at;

/* ---- broker ---------------------------------------------------------------- */
static int ask(const char *request, char *reply, size_t n) {
    if (!have_ark) { snprintf(reply, n, "this app holds no ark capability"); return -1; }
    /* The app speaks a small text language in its log; each phrase maps to
     * exactly one typed broker operation. */
    unsigned long pid = 0;
    long r;
    if (sscanf(request, "inspect process %lu", &pid) == 1)
        r = emuru_ark_simple(ARK_INSPECT_PROCESS, pid, 0, 0, reply, n);
    else if (sscanf(request, "terminate %lu", &pid) == 1)
        r = emuru_ark_simple(ARK_TERMINATE, pid, 0, 0, reply, n);
    else if (!strncmp(request, "inspect ", 8))
        r = emuru_ark_simple(ARK_INSPECT, 0, request + 8, 0, reply, n);
    else { snprintf(reply, n, "unknown request"); return -1; }
    if (r < 0 && !reply[0]) snprintf(reply, n, "ark error %ld", r);
    return 0;
}

static void log_push(const char *request, const char *reply, int approved) {
    if (log_count == LOG_N) { memmove(broker_log, broker_log + 1, sizeof(log_entry) * (LOG_N - 1)); log_count--; }
    log_entry *e = &broker_log[log_count++];
    snprintf(e->request, sizeof(e->request), "%s", request);
    snprintf(e->reply, sizeof(e->reply), "%s", reply);
    e->approved = approved;
}

static int find(uint64_t pid) {
    for (int i = 0; i < nproc; ++i) if (procs[i].pid == pid) return i;
    return -1;
}

/* Depth-first walk from the roots; children sorted by pid. */
static void walk(int i, int d, uint32_t mask, int last) {
    if (nrows >= MAXP || d > 30) return;
    order[nrows] = i; depth[nrows] = d; more_mask[nrows] = mask; last_child[nrows] = last;
    nrows++;
    int kids[MAXP], nk = 0;
    for (int j = 0; j < nproc; ++j)
        if (j != i && procs[j].parent == procs[i].pid && procs[j].pid != procs[i].pid) kids[nk++] = j;
    for (int a = 1; a < nk; ++a)
        for (int b = a; b > 0 && procs[kids[b]].pid < procs[kids[b - 1]].pid; --b) {
            int t = kids[b]; kids[b] = kids[b - 1]; kids[b - 1] = t;
        }
    uint32_t child_mask = mask | (last ? 0 : (1u << d));
    for (int k = 0; k < nk; ++k) walk(kids[k], d + 1, child_mask, k == nk - 1);
}

static void build_tree(void) {
    nrows = 0;
    int roots[MAXP], nr = 0;
    for (int i = 0; i < nproc; ++i)
        if (procs[i].parent == 0 || find(procs[i].parent) < 0 || procs[i].parent == procs[i].pid) roots[nr++] = i;
    for (int r = 0; r < nr; ++r) walk(roots[r], 0, 0, 1);
}

static void reap_workers(void) {
    for (int k = 0; k < nworkers;) {
        if (find(workers[k].pid) < 0) {
            emuru_process_wait(workers[k].pid);
            emuru_process_reap(workers[k].pid);
            workers[k] = workers[--nworkers];
        } else ++k;
    }
}

static void sample(int force) {
    uint64_t now = emuru_time_us();
    if (!force && last_sample && now - last_sample < 1000000) return;
    last_sample = now;
    emuru_system_query(&sys);
    have_storage = emuru_system_storage(&storage) >= 0;
    long n = emuru_system_processes(procs, MAXP);
    nproc = n < 0 ? 0 : (int)n;
    for (int i = 0; i < nproc; ++i) {
        procs[i].name[sizeof(procs[i].name) - 1] = 0;
        if (procs[i].pid == self_pid) {
            verdict[i] = V_SELF;
            snprintf(verdict_text[i], sizeof(verdict_text[i]),
                     "this is Authority itself; it holds only the capabilities listed on the right");
            continue;
        }
        char req[48];
        snprintf(req, sizeof(req), "inspect process %lu", (unsigned long)procs[i].pid);
        if (ask(req, verdict_text[i], sizeof(verdict_text[i])) < 0) { verdict[i] = V_UNKNOWN; continue; }
        verdict[i] = !strncmp(verdict_text[i], "denied", 6) ? V_OUTSIDE
                   : strstr(verdict_text[i], "control=") ? V_CONTAINED : V_UNKNOWN;
    }
    reap_workers();
    build_tree();
    if (selected_pid && find(selected_pid) < 0) selected_pid = 0;
    if (!selected_pid) selected_pid = self_pid;
}

/* ---- actions ----------------------------------------------------------------- */
static void terminate_selected(void) {
    if (!selected_pid) return;
    char req[48], reply[220];
    snprintf(req, sizeof(req), "terminate %lu", (unsigned long)selected_pid);
    if (selected_pid == self_pid) {
        /* Still asked of the broker: it is the one that says no. */
    }
    ask(req, reply, sizeof(reply));
    int ok = !strncmp(reply, "approved", 8);
    log_push(req, reply, ok);
    snprintf(decision, sizeof(decision), "%s", reply);
    decision_ok = ok;
    decision_at = emuru_time_us();
    sample(1);
}

static void spawn_worker(void) {
    char reply[200];
    if (nworkers >= MAX_WORKERS) {
        snprintf(decision, sizeof(decision), "worker limit reached; terminate one first");
        decision_ok = 0; decision_at = emuru_time_us();
        return;
    }
    emuru_process p;
    emuru_pipe none = { 0 };
    /* Least authority: no files, no GPU, no launcher, no ark. */
    long r = emuru_process_spawn("/system/bin/sleep", "3600", 0, none, &p);
    if (r < 0) {
        snprintf(reply, sizeof(reply), "spawn failed (%ld): this app needs the launcher capability", r);
        log_push("spawn sleep", reply, 0);
        snprintf(decision, sizeof(decision), "%s", reply);
        decision_ok = 0;
    } else {
        if (p.output.token) emuru_object_close(p.output.token);
        /* Drop the direct control capability: ending it must go through ark. */
        if (p.control) { emuru_object_close(p.control); p.control = 0; }
        workers[nworkers++] = p;
        snprintf(reply, sizeof(reply), "pid %lu started with zero grants; contained by pid %lu",
                 (unsigned long)p.pid, (unsigned long)self_pid);
        log_push("spawn /system/bin/sleep 3600", reply, 1);
        snprintf(decision, sizeof(decision), "%s", reply);
        decision_ok = 2;
        selected_pid = p.pid;
    }
    decision_at = emuru_time_us();
    sample(1);
}

/* ---- drawing helpers ----------------------------------------------------------- */
static float wrap(ui_gfx *g, ui_font *f, float x, float y, float w, uint32_t color, const char *s, int max_lines) {
    float lh = (float)f->line_height + 2;
    int lines = 0;
    while (*s && lines < max_lines) {
        size_t n = strlen(s), fit = 0, last_space = 0;
        while (fit < n && ui_text_width_n(f, s, fit + 1) <= w) { fit++; if (s[fit - 1] == ' ') last_space = fit; }
        if (fit < n && last_space) fit = last_space;
        if (!fit) fit = 1;
        if (g) ui_text_n(g, f, x, y + lines * lh, color, s, fit);
        s += fit;
        while (*s == ' ') s++;
        lines++;
    }
    return lines * lh;
}

static void fmt_duration(uint64_t us, char *out, size_t n) {
    uint64_t s = us / 1000000;
    if (s >= 3600) snprintf(out, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    else snprintf(out, n, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

/* 1.9G / 512M / 40K: fits under a gauge in a monospace rice. */
static void compact(uint64_t bytes, char *out, size_t n) {
    if (bytes >= (1ull << 30)) snprintf(out, n, "%.1fG", (double)bytes / (double)(1ull << 30));
    else if (bytes >= (1ull << 20)) snprintf(out, n, "%luM", (unsigned long)(bytes >> 20));
    else snprintf(out, n, "%luK", (unsigned long)(bytes >> 10));
}

static void ring(ui_gfx *g, float cx, float cy, float r, float t, uint32_t color, const char *label, const char *value) {
    const int N = 72;
    const float tau = 6.2831853f;
    t = kit_clampf(t, 0, 1);
    for (int i = 0; i < N; ++i) {
        float a0 = -tau / 4 + tau * i / N, a1 = -tau / 4 + tau * (i + 1) / N;
        int on = (float)(i + 1) / N <= t + 0.0001f;
        ui_line(g, cx + r * cosf(a0), cy + r * sinf(a0), cx + r * cosf(a1), cy + r * sinf(a1), 6, on ? color : K.border);
    }
    char pct[16];
    snprintf(pct, sizeof(pct), "%d%%", (int)(t * 100 + 0.5f));
    ui_text_box(g, K.bold, (ui_rect){ cx - r, cy - 10, 2 * r, 20 }, 1, K.text, pct);
    ui_text_box(g, K.small, (ui_rect){ cx - 60, cy + r + 8, 120, 16 }, 1, K.text, label);
    ui_text_box(g, K.small, (ui_rect){ cx - 60, cy + r + 24, 120, 16 }, 1, K.dim, value);
}

static void chip(ui_gfx *g, float *x, float *y, float x0, float max_x, const char *label, int held) {
    float w = ui_text_width(K.small, label) + 28;
    if (*x + w > max_x) { *x = x0; *y += 30; }
    ui_rect r = { *x, *y, w, 24 };
    if (held) ui_round(g, r.x, r.y, r.w, r.h, 12, UI_ALPHA(K.ok, 0x30));
    ui_border(g, r.x, r.y, r.w, r.h, 1, held ? K.ok : K.border);
    ui_circle(g, r.x + 11, r.y + 12, 3.5f, held ? K.ok : K.faint);
    ui_text_box(g, K.small, (ui_rect){ r.x + 20, r.y, r.w - 24, r.h }, 0, held ? K.text : K.faint, label);
    *x += w + 6;
}

static uint32_t verdict_color(int v) {
    return v == V_SELF ? K.accent : v == V_CONTAINED ? K.ok : v == V_OUTSIDE ? K.danger : K.faint;
}
static const char *verdict_word(int v) {
    return v == V_SELF ? "you" : v == V_CONTAINED ? "contained" : v == V_OUTSIDE ? "outside" : "unknown";
}

/* ---- panels ------------------------------------------------------------------ */
static void draw_header(ui_gfx *g, float w) {
    ui_fill(g, 0, 0, w, HEAD_H, K.panel);
    ui_fill(g, 0, HEAD_H - 1, w, 1, K.border);
    ui_icon(g, K.icons_big, ICON_LOCK, (ui_rect){ KIT_PAD, 14, 28, 28 }, K.accent);
    ui_text(g, K.title, KIT_PAD + 36, 12, K.text, "Authority");
    kit_label(g, K.small, (ui_rect){ KIT_PAD + 36, 42, w - 2 * KIT_PAD - 300, 20 }, 0, K.dim,
              "Who may act on whom. Every verdict below is the ark broker's own answer.");
    char facts[160], up[32];
    fmt_duration(sys.uptime_us, up, sizeof(up));
    if (have_cpu && cpu.tsc_mhz)
        snprintf(facts, sizeof(facts), "%u CPUs \xc2\xb7 %.1f GHz \xc2\xb7 up %s", sys.cpus, cpu.tsc_mhz / 1000.0, up);
    else
        snprintf(facts, sizeof(facts), "%u CPUs \xc2\xb7 up %s", sys.cpus, up);
    ui_text_box(g, K.body, (ui_rect){ w - 320 - KIT_PAD, 12, 320, 24 }, 2, K.text, facts);
    char who[96];
    snprintf(who, sizeof(who), "this app: pid %lu \xc2\xb7 %d processes", (unsigned long)self_pid, nproc);
    ui_text_box(g, K.small, (ui_rect){ w - 320 - KIT_PAD, 38, 320, 20 }, 2, K.dim, who);
}

static const char *const try_steps[3] = {
    "Select desktop or init and press Terminate. Ark refuses: this app did not create them, and no process "
    "anywhere holds a master key that could override that.",
    "Press Spawn child. Authority starts /system/bin/sleep with zero grants: no files, no GPU, no launcher, "
    "no ark. It appears under this app in the tree.",
    "Select the child and press Terminate (or Delete). Ark approves, because this app contains it. The same "
    "rule binds every process, AI agents and robot controllers included.",
};

static void draw_tree(ui_app *a, ui_gfx *g, ui_rect area) {
    /* Column header */
    ui_fill(g, area.x, area.y, area.w, 30, K.surface);
    /* The long label shortens before it can run into the right-hand one. */
    const char *verdict_head = "BROKER VERDICT";
    float head_w = ui_text_width(K.small, verdict_head) + SCROLL_W + 24;
    const char *tree = "CONTAINMENT TREE  (parent created child)";
    if (ui_text_width(K.small, tree) > area.w - head_w - 12) tree = "CONTAINMENT TREE";
    if (ui_text_width(K.small, tree) > area.w - head_w - 12) tree = "TREE";
    ui_text_box(g, K.small, (ui_rect){ area.x + 12, area.y, area.w - head_w - 12, 30 }, 0, K.dim, tree);
    ui_text_box(g, K.small, (ui_rect){ area.x, area.y, area.w - SCROLL_W - 12, 30 }, 2, K.dim, verdict_head);
    ui_fill(g, area.x, area.y + 29, area.w, 1, K.border);
    float top = area.y + 30, view = area.h - 30, list_w = area.w - SCROLL_W;
    float content = nrows * (float)ROW_H + 8;
    if (a->wheel && ui_inside(a, area)) scroll_y -= a->wheel * ROW_H * 2;
    scroll_y = kit_clampf(scroll_y, 0, kit_maxf(0, content - view));
    ui_clip_push(g, area.x, top, list_w, view);
    uint64_t now = emuru_time_us();
    for (int r = 0; r < nrows; ++r) {
        int i = order[r];
        const emuru_process_info *p = &procs[i];
        float y = top + 4 + r * (float)ROW_H - scroll_y;
        if (y + ROW_H < top || y > top + view) continue;
        ui_rect row = { area.x, y, list_w, ROW_H };
        int over = ui_inside(a, row) && a->mouse_y >= top && a->mouse_y < top + view;
        if (over && a->mouse_pressed) selected_pid = p->pid;
        int sel = selected_pid == p->pid;
        if (verdict[i] == V_CONTAINED) ui_fill(g, row.x, row.y, row.w, row.h, UI_ALPHA(K.ok, K.dark ? 0x1a : 0x14));
        if (verdict[i] == V_SELF) ui_fill(g, row.x, row.y, row.w, row.h, UI_ALPHA(K.accent, K.dark ? 0x1a : 0x14));
        kit_row_bg(g, row, sel, over && !sel, 0);
        /* Connectors */
        float cy = y + ROW_H * 0.5f;
        uint32_t line = kit_mix(K.border, K.dim, 0.4f);
        for (int d = 0; d < depth[r]; ++d) {
            float lx = area.x + 20 + d * INDENT;
            if (d == depth[r] - 1) {
                ui_fill(g, lx, y, 1.5f, last_child[r] ? ROW_H * 0.5f : ROW_H, line);
                ui_fill(g, lx, cy, INDENT - 6, 1.5f, line);
            } else if (more_mask[r] & (1u << (d + 1))) {
                ui_fill(g, lx, y, 1.5f, ROW_H, line);
            }
        }
        float x = area.x + 20 + depth[r] * INDENT;
        uint32_t vc = verdict_color(verdict[i]);
        ui_circle(g, x, cy, 5, vc);
        if (verdict[i] == V_OUTSIDE) ui_circle(g, x, cy, 2.5f, K.bg);
        char label[96];
        snprintf(label, sizeof(label), "%s", p->name[0] ? p->name : "(unnamed)");
        float nx = x + 12;
        ui_font *nf = verdict[i] == V_SELF ? K.bold : K.body;
        float nw = ui_text_width(nf, label);
        float right_w = 150;
        kit_label(g, nf, (ui_rect){ nx, y, list_w - (nx - area.x) - right_w, ROW_H }, 0, K.text, label);
        char meta[48], run[24];
        fmt_duration(now > p->started_us ? now - p->started_us : 0, run, sizeof(run));
        snprintf(meta, sizeof(meta), "pid %lu \xc2\xb7 %s", (unsigned long)p->pid, run);
        float mx = nx + nw + 10;
        if (mx + ui_text_width(K.small, meta) < area.x + list_w - right_w)
            ui_text_box(g, K.small, (ui_rect){ mx, y, 200, ROW_H }, 0, K.dim, meta);
        /* Verdict pill */
        const char *word = verdict_word(verdict[i]);
        float pw = ui_text_width(K.small, word) + 20;
        ui_rect pill = { area.x + list_w - pw - 12, y + 6, pw, ROW_H - 12 };
        ui_round(g, pill.x, pill.y, pill.w, pill.h, pill.h * 0.5f, UI_ALPHA(vc, 0x2c));
        ui_text_box(g, K.small, pill, 1, vc, word);
    }
    ui_clip_pop(g);
    /* A guided experiment, when the tree leaves room for it. */
    float card_w = kit_minf(680, area.w - 2 * KIT_PAD);
    float card_h = 52 + 3 * 8;
    for (int k = 0; k < 3; ++k) card_h += wrap(0, K.small, 0, 0, card_w - 2 * KIT_PAD - 28, 0, try_steps[k], 4);
    if (content + card_h + 32 < view && area.w > 420) {
        ui_rect c = { area.x + KIT_PAD, top + view - card_h - KIT_PAD, card_w, card_h };
        ui_round(g, c.x, c.y, c.w, c.h, 8, K.surface);
        ui_border(g, c.x, c.y, c.w, c.h, 1, K.border);
        ui_text(g, K.bold, c.x + KIT_PAD, c.y + 14, K.text, "Try it: authority is containment, not rank");
        float sy = c.y + 44;
        for (int k = 0; k < 3; ++k) {
            char n[4];
            snprintf(n, sizeof(n), "%d", k + 1);
            ui_circle(g, c.x + KIT_PAD + 9, sy + 8, 9, K.sel);
            ui_text_box(g, K.small, (ui_rect){ c.x + KIT_PAD, sy - 1, 18, 18 }, 1, K.text, n);
            sy += wrap(g, K.small, c.x + KIT_PAD + 28, sy, c.w - 2 * KIT_PAD - 28, K.dim, try_steps[k], 4) + 8;
        }
    }
    kit_scrollbar(a, g, 70, (ui_rect){ area.x + area.w - SCROLL_W, top, SCROLL_W, view }, &scroll_y, content, view);
}

static void section(ui_gfx *g, float x, float y, float w, const char *title) {
    ui_text(g, K.small, x, y, K.dim, title);
    ui_fill(g, x + ui_text_width(K.small, title) + 8, y + 8, w - ui_text_width(K.small, title) - 8, 1, K.border);
}

static void draw_side(ui_app *a, ui_gfx *g, ui_rect area) {
    ui_fill(g, area.x, area.y, area.w, area.h, K.surface);
    ui_fill(g, area.x, area.y, 1, area.h, K.border);
    float x = area.x + KIT_PAD, w = area.w - 2 * KIT_PAD, y = area.y + 12;
    float bottom = area.y + area.h;

    /* Gauges */
    section(g, x, y, w, "RESOURCES");
    y += 22;
    float used_mem = sys.memory_total ? 1.0f - (float)sys.memory_free / (float)sys.memory_total : 0;
    char v1[32], v2[32], v3[32], a1[16], a2[16];
    compact(sys.memory_total - sys.memory_free, a1, sizeof(a1));
    compact(sys.memory_total, a2, sizeof(a2));
    snprintf(v1, sizeof(v1), "%s / %s", a1, a2);
    float used_store = 0, used_journal = 0;
    if (have_storage && storage.total_blocks) {
        used_store = 1.0f - (float)storage.free_blocks / (float)storage.total_blocks;
        compact((storage.total_blocks - storage.free_blocks) * storage.block_size, a1, sizeof(a1));
        compact(storage.total_blocks * storage.block_size, a2, sizeof(a2));
        snprintf(v2, sizeof(v2), "%s / %s", a1, a2);
    } else snprintf(v2, sizeof(v2), "n/a");
    if (have_storage && storage.journal_total) {
        used_journal = (float)storage.journal_used / (float)storage.journal_total;
        snprintf(v3, sizeof(v3), "%lu objects", (unsigned long)storage.objects);
    } else snprintf(v3, sizeof(v3), "n/a");
    float rr = 30, col = w / 3;
    ring(g, x + col * 0.5f, y + rr + 6, rr, used_mem, K.accent, "Memory", v1);
    ring(g, x + col * 1.5f, y + rr + 6, rr, used_store, K.ok, "ObjectFS", v2);
    ring(g, x + col * 2.5f, y + rr + 6, rr, used_journal, K.warn, "Journal", v3);
    y += 2 * rr + 6 + 48;

    /* This app's capabilities */
    section(g, x, y, w, "CAPABILITIES THIS APP HOLDS");
    y += 22;
    const emuru_environment *env = emuru_env();
    float cx = x;
    chip(g, &cx, &y, x, x + w, "Files", env->filesystem != 0);
    chip(g, &cx, &y, x, x + w, "Launcher", env->launcher != 0);
    chip(g, &cx, &y, x, x + w, "GPU", env->gpu != 0);
    chip(g, &cx, &y, x, x + w, "Ark (request)", env->ark != 0);
    chip(g, &cx, &y, x, x + w, "Input", env->input != 0);
    chip(g, &cx, &y, x, x + w, "Display", env->display != 0);
    y += 34;
    y += wrap(g, K.small, x, y, w, K.faint,
              "Granted by whoever launched this app, one flag at a time. Absent means absent: there is no root to fall back on.", 3);
    y += 10;

    /* Selected process */
    section(g, x, y, w, "SELECTED PROCESS");
    y += 22;
    int i = find(selected_pid);
    if (i >= 0) {
        const emuru_process_info *p = &procs[i];
        uint32_t vc = verdict_color(verdict[i]);
        ui_circle(g, x + 6, y + 10, 5, vc);
        kit_label(g, K.bold, (ui_rect){ x + 18, y, w - 18, 20 }, 0, K.text, p->name);
        y += 22;
        char meta[96];
        int pi = find(p->parent);
        snprintf(meta, sizeof(meta), "pid %lu \xc2\xb7 created by %s (pid %lu)", (unsigned long)p->pid,
                 pi >= 0 ? procs[pi].name : "kernel", (unsigned long)p->parent);
        kit_label(g, K.small, (ui_rect){ x, y, w, 18 }, 0, K.dim, meta);
        y += 22;
        ui_rect quote = { x, y, w, 0 };
        float th = wrap(0, K.small, x + 12, y + 8, w - 20, K.text, verdict_text[i], 4);
        quote.h = th + 16;
        ui_fill(g, quote.x, quote.y, quote.w, quote.h, K.bg);
        ui_fill(g, quote.x, quote.y, 3, quote.h, vc);
        wrap(g, K.small, x + 12, y + 8, w - 20, K.text, verdict_text[i], 4);
        y += quote.h + 10;
        float bw = (w - KIT_GAP) / 2;
        if (kit_button_ex(a, g, 1, (ui_rect){ x, y, bw, KIT_ROW }, "Terminate", ICON_CLOSE, KIT_PRIMARY, have_ark, 0))
            terminate_selected();
        if (kit_button_ex(a, g, 2, (ui_rect){ x + bw + KIT_GAP, y, bw, KIT_ROW }, "Spawn child", ICON_ADD, KIT_BUTTON,
                          env->launcher != 0, 0))
            spawn_worker();
        y += KIT_ROW + 10;
    }

    /* Latest decision */
    if (decision[0] && emuru_time_us() - decision_at < 12000000) {
        uint32_t c = decision_ok == 1 ? K.ok : decision_ok == 2 ? K.accent : K.danger;
        float th = wrap(0, K.small, x + 12, 0, w - 20, K.text, decision, 3);
        ui_rect box = { x, y, w, th + 32 };
        ui_round(g, box.x, box.y, box.w, box.h, 6, UI_ALPHA(c, 0x24));
        ui_border(g, box.x, box.y, box.w, box.h, 1, c);
        ui_text(g, K.bold, x + 12, y + 6, c, decision_ok == 1 ? "APPROVED BY ARK" : decision_ok == 2 ? "CHILD STARTED" : "DENIED BY ARK");
        wrap(g, K.small, x + 12, y + 24, w - 20, K.text, decision, 3);
        y += box.h + 10;
    }

    /* Broker log */
    if (y + 60 < bottom) {
        section(g, x, y, w, "BROKER LOG");
        y += 22;
        if (!log_count) {
            wrap(g, K.small, x, y, w, K.faint,
                 "Select any process and press Terminate. Ark approves only processes this app contains; "
                 "spawn a worker to see an approval.", 4);
        }
        ui_font *mono = ui_font_get("mono", 12);
        for (int k = log_count - 1; k >= 0 && y + 36 < bottom; --k) {
            const log_entry *e = &broker_log[k];
            char line[64];
            snprintf(line, sizeof(line), "> %s", e->request);
            kit_label(g, mono, (ui_rect){ x, y, w, 16 }, 0, K.text, line);
            y += 16;
            char reply[220];
            snprintf(reply, sizeof(reply), "< %s", e->reply);
            y += wrap(g, mono, x, y, w, e->approved ? K.ok : K.danger, reply, 2) + 6;
        }
    }
}

static void draw_footer(ui_gfx *g, float w, float h) {
    ui_fill(g, 0, h - FOOT_H, w, FOOT_H, K.panel);
    ui_fill(g, 0, h - FOOT_H, w, 1, K.border);
    float x = KIT_PAD;
    struct { int v; const char *t; } legend[] = {
        { V_SELF, "this app" }, { V_CONTAINED, "contained: ark will approve" }, { V_OUTSIDE, "outside: ark will deny" },
    };
    for (int i = 0; i < 3; ++i) {
        ui_circle(g, x + 5, h - FOOT_H / 2, 5, verdict_color(legend[i].v));
        x += 14;
        float tw = ui_text_width(K.small, legend[i].t);
        ui_text_box(g, K.small, (ui_rect){ x, h - FOOT_H, tw + 4, FOOT_H }, 0, K.dim, legend[i].t);
        x += tw + 20;
    }
    kit_label(g, K.small, (ui_rect){ x, h - FOOT_H, w - x - KIT_PAD, FOOT_H }, 2, K.faint,
              "No root. No ambient authority. A process may act only on what it created.");
}

static void draw(ui_app *a, ui_gfx *g) {
    sample(0);
    float w = (float)a->width, h = (float)a->height;
    ui_fill(g, 0, 0, w, h, K.bg);
    draw_header(g, w);
    float side_w = w >= 820 ? SIDE_W : kit_maxf(300, w * 0.45f);
    ui_rect tree = { 0, HEAD_H, w - side_w, h - HEAD_H - FOOT_H };
    ui_rect side = { w - side_w, HEAD_H, side_w, h - HEAD_H - FOOT_H };
    draw_tree(a, g, tree);
    draw_side(a, g, side);
    draw_footer(g, w, h);
    a->redraw_interval_us = a->hidden ? 0 : 1000000;
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || e->value == 0) return;
    int r = -1;
    for (int k = 0; k < nrows; ++k) if (procs[order[k]].pid == selected_pid) r = k;
    if (e->code == EMURU_KEY_DOWN && r + 1 < nrows) selected_pid = procs[order[r + 1]].pid;
    else if (e->code == EMURU_KEY_UP && r > 0) selected_pid = procs[order[r - 1]].pid;
    else if (e->code == EMURU_KEY_DELETE) terminate_selected();
    else if (e->code == EMURU_KEY_F5) sample(1);
    app.dirty = 1;
}

int main(void) {
    const emuru_environment *env = emuru_env();
    self_pid = env->pid;
    have_ark = env->ark != 0;
    have_cpu = emuru_system_cpu(&cpu) >= 0;
    if (ui_app_init(&app, "Authority", 1040, 680, 640, 460, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    sample(1);
    char reply[200];
    if (ask("inspect principal", reply, sizeof(reply)) == 0) log_push("inspect principal", reply, 1);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
