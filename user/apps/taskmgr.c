/* Task Manager — live process list and performance graphs.
 * Columns fold away on narrow windows, the list scrolls and sorts, and the
 * window only repaints twice a second while it is actually visible.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <emuru/object.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>
#include "kit.h"

#define SAMPLES 90
#define TAB_H 40
#define HEAD_H 32
#define ROW_H 32
#define FOOT_H 32
#define SCROLL_W 12

static ui_app app;
static emuru_process_info procs[64];
static int order[64];
static int proc_count;
static float mem_history[SAMPLES], frame_history[SAMPLES];
static int history_len;
static emuru_system_info sys;
static int tab;
static uint64_t selected_pid;
static int sort_key = 5, sort_desc = 1;  /* 0 name, 1 pid, 2 parent, 3 running, 4 session, 5 cpu */
/* CPU share of one processor since the previous sample, per procs[] row. */
static float cpu_pct[64];
static struct { uint64_t pid, cpu_us; } cpu_prev[64];
static int cpu_prev_count;
static uint64_t cpu_prev_at;
static float scroll_y;
static uint64_t last_sample;
static uint64_t last_present_count;
static float fps;
/* Ark session per pid (who each process acts for), from the broker. */
static struct { uint64_t pid; char user[24]; int elevated; } sessions[64];
static int session_count;
static char status_text[200];
static int status_ok;
static uint64_t status_at;

static void sample_sessions(void) {
    static char reply[4096];
    session_count = 0;
    if (!emuru_env()->ark || emuru_ark_simple(ARK_PROCESSES, 0, 0, 0, reply, sizeof(reply)) < 0) return;
    for (char *line = reply; *line && session_count < 64;) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        unsigned long pid;
        char user[24] = "", flag[16] = "";
        if (sscanf(line, "%lu\t%23s\t%15s", &pid, user, flag) >= 2) {
            sessions[session_count].pid = pid;
            snprintf(sessions[session_count].user, sizeof(sessions[0].user), "%s", user);
            sessions[session_count].elevated = !strcmp(flag, "elevated");
            session_count++;
        }
        if (!nl) break;
        line = nl + 1;
    }
}

static const char *user_of(uint64_t pid) {
    for (int i = 0; i < session_count; ++i)
        if (sessions[i].pid == pid) return sessions[i].user;
    return "?";
}

static void set_status(int ok, const char *text) {
    snprintf(status_text, sizeof(status_text), "%s", text);
    size_t n = strlen(status_text);
    while (n && status_text[n - 1] == '\n') status_text[--n] = 0;
    status_ok = ok;
    status_at = emuru_time_us();
}

/* End a process, or its whole tree (children first). The broker applies the
 * proc.terminate policy: your own session's processes, or anything but pid 1
 * while the owner is elevated. Its answer is shown verbatim. */
static void end_task(uint64_t pid, int tree) {
    if (!pid) return;
    if (!emuru_env()->ark) { set_status(0, "Task Manager holds no ark capability"); return; }
    uint64_t doomed[64];
    int count = 0;
    doomed[count++] = pid;
    for (int i = 0; tree && i < count; ++i)
        for (int k = 0; k < proc_count && count < 64; ++k)
            if (procs[k].parent == doomed[i] && procs[k].pid != emuru_env()->pid) doomed[count++] = procs[k].pid;
    char reply[256] = "";
    long r = 0;
    int ended = 0;
    for (int i = count - 1; i >= 0; --i) {
        r = emuru_ark_simple(ARK_TERMINATE, doomed[i], 0, 0, reply, sizeof(reply));
        if (r == 0) ended++;
        else break;
    }
    if (r == 0 && count > 1) {
        char t[64];
        snprintf(t, sizeof(t), "ended %d processes", ended);
        set_status(1, t);
    } else {
        set_status(r == 0, reply[0] ? reply : "denied");
    }
    last_sample = 0;
}

static void sample(void) {
    uint64_t now = emuru_time_us();
    if (now - last_sample < 450000 && history_len) return;
    emuru_system_query(&sys);
    proc_count = (int)emuru_system_processes(procs, 64);
    if (proc_count < 0) proc_count = 0;
    /* CPU%: the scheduler's per-process time, differenced between samples. */
    for (int i = 0; i < proc_count; ++i) {
        cpu_pct[i] = 0;
        for (int k = 0; k < cpu_prev_count; ++k)
            if (cpu_prev[k].pid == procs[i].pid && cpu_prev_at && now > cpu_prev_at && procs[i].cpu_us >= cpu_prev[k].cpu_us)
                cpu_pct[i] = 100.0f * (float)(procs[i].cpu_us - cpu_prev[k].cpu_us) / (float)(now - cpu_prev_at);
    }
    cpu_prev_count = 0;
    for (int i = 0; i < proc_count; ++i) { cpu_prev[cpu_prev_count].pid = procs[i].pid; cpu_prev[cpu_prev_count++].cpu_us = procs[i].cpu_us; }
    cpu_prev_at = now;
    sample_sessions();
    rl_stats st;
    rl_statistics(&st);
    float dt = last_sample ? (now - last_sample) / 1e6f : 0.5f;
    if (last_present_count && dt > 0) fps = (st.presents - last_present_count) / dt;
    last_present_count = st.presents;
    last_sample = now;
    if (history_len == SAMPLES) {
        memmove(mem_history, mem_history + 1, (SAMPLES - 1) * sizeof(float));
        memmove(frame_history, frame_history + 1, (SAMPLES - 1) * sizeof(float));
        history_len--;
    }
    mem_history[history_len] = sys.memory_total ? 1.0f - (float)sys.memory_free / (float)sys.memory_total : 0;
    frame_history[history_len] = fps > 60 ? 1.0f : fps / 60.0f;
    history_len++;
}

static int by(const void *pa, const void *pb) {
    const emuru_process_info *a = &procs[*(const int *)pa], *b = &procs[*(const int *)pb];
    int r = 0;
    switch (sort_key) {
    case 0: r = emuru_strcasecmp(a->name, b->name); break;
    case 1: r = a->pid < b->pid ? -1 : a->pid > b->pid; break;
    case 2: r = a->parent < b->parent ? -1 : a->parent > b->parent; break;
    case 4: r = strcmp(user_of(a->pid), user_of(b->pid)); break;
    case 5: {
        float ca = cpu_pct[a - procs], cb = cpu_pct[b - procs];
        r = ca < cb ? -1 : ca > cb;
        break;
    }
    default: r = a->started_us < b->started_us ? 1 : a->started_us > b->started_us ? -1 : 0; break;   /* oldest first = longest running */
    }
    if (!r) r = a->pid < b->pid ? -1 : 1;
    return sort_desc ? -r : r;
}

static void fmt_run(uint64_t now, uint64_t started, char *out, size_t n) {
    uint64_t s = now > started ? (now - started) / 1000000 : 0;
    if (s >= 3600) snprintf(out, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    else snprintf(out, n, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

static void graph(ui_gfx *g, ui_rect r, const float *data, int n, uint32_t color) {
    ui_fill(g, r.x, r.y, r.w, r.h, K.bg);
    for (int i = 1; i < 4; ++i) ui_fill(g, r.x, r.y + r.h * i / 4, r.w, 1, K.border);
    float step = r.w / (SAMPLES - 1);
    for (int i = 1; i < n; ++i) {
        float x0 = r.x + r.w - (n - i) * step, x1 = x0 + step;
        float y0 = r.y + r.h - data[i - 1] * r.h, y1 = r.y + r.h - data[i] * r.h;
        float yl = y0 < y1 ? y0 : y1;
        ui_fill(g, x0, yl, step + 0.5f, r.y + r.h - yl, UI_ALPHA(color, 0x28));
        ui_line(g, x0, y0, x1, y1, 1.6f, color);
    }
    ui_border(g, r.x, r.y, r.w, r.h, 1, K.border);
}

static void head_cell(ui_app *a, ui_gfx *g, ui_rect r, const char *label, int key, int align) {
    int over = ui_inside(a, r);
    if (over) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
    if (over && a->mouse_pressed) {
        if (sort_key == key) sort_desc = !sort_desc; else { sort_key = key; sort_desc = 0; }
    }
    ui_rect t = { r.x + 8, r.y, r.w - 16, r.h };
    ui_text_box(g, K.small, t, align, sort_key == key ? K.text : K.dim, label);
    if (sort_key == key) {
        float tw = ui_text_width(K.small, label);
        float ax = align == 2 ? t.x + t.w - tw - 18 : t.x + tw + 2;
        ui_icon(g, ui_font_get("icons", 16), sort_desc ? ICON_EXPAND : ICON_CHEVRON_UP, (ui_rect){ ax, r.y, 16, r.h }, K.dim);
    }
}

static void draw_processes(ui_app *a, ui_gfx *g, float w, float h) {
    int show_parent = w >= 640, show_run = w >= 420, show_user = w >= 520, show_cpu = w >= 340;
    float run_w = show_run ? 96 : 0, parent_w = show_parent ? 80 : 0, pid_w = 72, user_w = show_user ? 112 : 0;
    float cpu_w = show_cpu ? 96 : 0;
    float cols_w = user_w + cpu_w + pid_w + parent_w + run_w;
    float top = TAB_H + HEAD_H, view = h - top - FOOT_H, list_w = w - SCROLL_W;
    ui_fill(g, 0, TAB_H, w, HEAD_H, K.panel);
    ui_fill(g, 0, top - 1, w, 1, K.border);
    head_cell(a, g, (ui_rect){ 8, TAB_H, list_w - cols_w - 8, HEAD_H }, "Name", 0, 0);
    float x = list_w - cols_w;
    if (show_user) { head_cell(a, g, (ui_rect){ x, TAB_H, user_w, HEAD_H }, "Session", 4, 0); x += user_w; }
    if (show_cpu) { head_cell(a, g, (ui_rect){ x, TAB_H, cpu_w, HEAD_H }, "CPU", 5, 2); x += cpu_w; }
    head_cell(a, g, (ui_rect){ x, TAB_H, pid_w, HEAD_H }, "PID", 1, 2);
    x += pid_w;
    if (show_parent) { head_cell(a, g, (ui_rect){ x, TAB_H, parent_w, HEAD_H }, "Parent", 2, 2); x += parent_w; }
    if (show_run) head_cell(a, g, (ui_rect){ x, TAB_H, run_w, HEAD_H }, "Running", 3, 2);
    for (int i = 0; i < proc_count; ++i) order[i] = i;
    qsort(order, (size_t)proc_count, sizeof(int), by);
    float content = proc_count * (float)ROW_H;
    if (a->wheel) scroll_y -= a->wheel * ROW_H * 2;
    scroll_y = kit_clampf(scroll_y, 0, kit_maxf(0, content - view));
    uint64_t now = emuru_time_us();
    ui_clip_push(g, 0, top, list_w, view);
    for (int i = 0; i < proc_count; ++i) {
        const emuru_process_info *p = &procs[order[i]];
        ui_rect r = { 0, top + i * (float)ROW_H - scroll_y, list_w, ROW_H };
        if (r.y + ROW_H < top) continue;
        if (r.y > top + view) break;
        int over = ui_inside(a, r) && a->mouse_y >= top && a->mouse_y < top + view;
        if (over && a->mouse_pressed) selected_pid = p->pid;
        kit_row_bg(g, r, selected_pid == p->pid, over, i & 1);
        kit_label(g, K.body, (ui_rect){ 12, r.y, list_w - cols_w - 20, ROW_H }, 0, K.text, p->name);
        char t[32];
        float cx = list_w - cols_w;
        if (show_user) {
            kit_label(g, K.body, (ui_rect){ cx, r.y, user_w - 8, ROW_H }, 0, K.dim, user_of(p->pid));
            cx += user_w;
        }
        if (show_cpu) {
            float pct = cpu_pct[order[i]];
            /* A bar behind the number: full width is one whole processor. */
            float bw = (cpu_w - 16) * kit_clampf(pct / 100.0f, 0, 1);
            if (bw > 0.5f) ui_round(g, cx + 4, r.y + 6, bw, ROW_H - 12, 3, UI_ALPHA(K.accent, pct > 50 ? 0x70 : 0x40));
            snprintf(t, sizeof(t), "%.1f%%", pct);
            ui_text_box(g, K.body, (ui_rect){ cx, r.y, cpu_w - 8, ROW_H }, 2, pct >= 1 ? K.text : K.dim, t);
            cx += cpu_w;
        }
        snprintf(t, sizeof(t), "%lu", (unsigned long)p->pid);
        ui_text_box(g, K.body, (ui_rect){ cx, r.y, pid_w - 8, ROW_H }, 2, K.text, t);
        cx += pid_w;
        if (show_parent) {
            snprintf(t, sizeof(t), "%lu", (unsigned long)p->parent);
            ui_text_box(g, K.body, (ui_rect){ cx, r.y, parent_w - 8, ROW_H }, 2, K.dim, t);
            cx += parent_w;
        }
        if (show_run) {
            fmt_run(now, p->started_us, t, sizeof(t));
            ui_text_box(g, K.body, (ui_rect){ cx, r.y, run_w - 8, ROW_H }, 2, K.dim, t);
        }
    }
    if (!proc_count) ui_text_box(g, K.body, (ui_rect){ 0, top + 24, list_w, 32 }, 1, K.dim, "No processes");
    ui_clip_pop(g);
    kit_scrollbar(a, g, 60, (ui_rect){ w - SCROLL_W, top, SCROLL_W, view }, &scroll_y, content, view);
    /* Footer summary */
    ui_fill(g, 0, h - FOOT_H, w, FOOT_H, K.panel);
    ui_fill(g, 0, h - FOOT_H, w, 1, K.border);
    char summary[128];
    snprintf(summary, sizeof(summary), "%d processes  \xc2\xb7  %u CPU%s  \xc2\xb7  %lu / %lu MB", proc_count, sys.cpus, sys.cpus == 1 ? "" : "s",
             (unsigned long)((sys.memory_total - sys.memory_free) >> 20), (unsigned long)(sys.memory_total >> 20));
    float bw = 96, by = h - FOOT_H + 3, bh = FOOT_H - 6;
    int can = selected_pid != 0;
    if (kit_button_ex(a, g, 0x7a51, (ui_rect){ w - KIT_PAD - bw, by, bw, bh }, "End task", 0, KIT_PRIMARY, can, 0) ||
        (can && a->key_pressed == EMURU_KEY_DELETE))
        end_task(selected_pid, 0);
    if (kit_button_ex(a, g, 0x7a52, (ui_rect){ w - KIT_PAD - 2 * bw - 8, by, bw, bh }, "End tree", 0, KIT_BUTTON, can, 0))
        end_task(selected_pid, 1);
    float text_w = w - 2 * KIT_PAD - 2 * bw - 16;
    if (status_text[0] && emuru_time_us() - status_at < 6000000)
        kit_label(g, K.small, (ui_rect){ KIT_PAD, h - FOOT_H, text_w, FOOT_H }, 0, status_ok ? K.ok : K.danger, status_text);
    else
        kit_label(g, K.small, (ui_rect){ KIT_PAD, h - FOOT_H, text_w, FOOT_H }, 0, K.dim, summary);
}

static void draw_performance(ui_app *a, ui_gfx *g, float w, float h) {
    (void)a;
    int two = w >= 640;
    float cw_ = two ? (w - 3 * KIT_PAD) / 2 : w - 2 * KIT_PAD;
    float gh = kit_clampf((h - TAB_H - 280) / (two ? 1 : 2), 96, 180);
    float y = TAB_H + KIT_PAD;
    char buf[96];
    /* Memory */
    float mx = KIT_PAD;
    ui_text(g, K.bold, mx, y, K.text, "Memory");
    unsigned long used = (unsigned long)((sys.memory_total - sys.memory_free) >> 20), total = (unsigned long)(sys.memory_total >> 20);
    snprintf(buf, sizeof(buf), "%lu / %lu MB  (%d%%)", used, total, total ? (int)(used * 100 / total) : 0);
    ui_text_box(g, K.small, (ui_rect){ mx, y, cw_, 20 }, 2, K.dim, buf);
    graph(g, (ui_rect){ mx, y + 28, cw_, gh }, mem_history, history_len, K.accent);
    ui_text(g, K.small, mx, y + 28 + gh + 4, K.faint, "60 s");
    ui_text_box(g, K.small, (ui_rect){ mx, y + 28 + gh + 4, cw_, 16 }, 2, K.faint, "now");
    /* GPU */
    float gx = two ? 2 * KIT_PAD + cw_ : KIT_PAD, gy = two ? y : y + 28 + gh + 32;
    ui_text(g, K.bold, gx, gy, K.text, "GPU \xc2\xb7 Rayleigh");
    snprintf(buf, sizeof(buf), "%.0f presents/s", fps);
    ui_text_box(g, K.small, (ui_rect){ gx, gy, cw_, 20 }, 2, K.dim, buf);
    graph(g, (ui_rect){ gx, gy + 28, cw_, gh }, frame_history, history_len, K.ok);
    ui_text(g, K.small, gx, gy + 28 + gh + 4, K.faint, "60 s");
    ui_text_box(g, K.small, (ui_rect){ gx, gy + 28 + gh + 4, cw_, 16 }, 2, K.faint, "60/s");
    /* Facts, tabular */
    rl_device_info info;
    rl_query(&info);
    float fy = (two ? y : gy) + 28 + gh + 36;
    uint64_t s = sys.uptime_us / 1000000;
    char v[4][64];
    snprintf(v[0], 64, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    snprintf(v[1], 64, "%u logical processors", sys.cpus);
    snprintf(v[2], 64, "%s", info.backend == RL_BACKEND_GPU ? "VirGL (host GPU)" : "Software rasteriser");
    snprintf(v[3], 64, "%u x %u", info.display_width, info.display_height);
    static const char *keys[4] = { "Uptime", "CPUs", "GPU backend", "Display" };
    float two_col = w >= 640;
    for (int i = 0; i < 4; ++i) {
        float fx = two_col ? KIT_PAD + (i % 2) * (cw_ + KIT_PAD) : KIT_PAD;
        float yy = two_col ? fy + (i / 2) * 32 : fy + i * 32;
        if (yy + 32 > h) continue;
        ui_text_box(g, K.body, (ui_rect){ fx, yy, 112, 32 }, 0, K.dim, keys[i]);
        kit_label(g, K.body, (ui_rect){ fx + 112, yy, cw_ - 112, 32 }, 0, K.text, v[i]);
    }
}

static void draw(ui_app *a, ui_gfx *g) {
    sample();
    float w = (float)a->width, h = (float)a->height;
    ui_fill(g, 0, 0, w, h, K.bg);
    ui_fill(g, 0, 0, w, TAB_H, K.panel);
    ui_fill(g, 0, TAB_H - 1, w, 1, K.border);
    static const char *tabs[] = { "Processes", "Performance" };
    float tab_w = kit_minf(144, (w - 16) / 2);
    for (int i = 0; i < 2; ++i) {
        ui_rect r = { 8 + i * tab_w, 0, tab_w, TAB_H - 1 };
        int over = ui_inside(a, r);
        if (over && tab != i) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
        if (over && a->mouse_pressed) tab = i;
        ui_text_box(g, tab == i ? K.bold : K.body, r, 1, tab == i ? K.text : K.dim, tabs[i]);
        if (tab == i) ui_fill(g, r.x + 8, r.y + r.h - 2, r.w - 16, 2, K.accent);
    }
    if (tab == 0) draw_processes(a, g, w, h); else draw_performance(a, g, w, h);
    /* Repaint only while visible; nothing else needs a timer. */
    a->redraw_interval_us = a->hidden ? 0 : 500000;
}

int main(void) {
    if (ui_app_init(&app, "Task Manager", 760, 520, 320, 280, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    app.draw = draw;
    ui_app_run(&app);
    return 0;
}
