/* Scope — a logic-analyser view of the kernel. Every CPU has a lock-free
 * trace ring; this app samples the newest records and draws them as a
 * timeline (one lane per CPU) with a live event-rate table. */
#include <stdio.h>
#include <string.h>
#include <emuru/object.h>
#include "../ui/ui.h"

#define BG    0xff0a0c0fu
#define PANEL 0xff12161au
#define LINE  0xff262c33u
#define TEXT  0xffe9e4d9u
#define DIM   0xff8a929bu
#define FAINT 0xff4a525au
#define AMBER 0xffd8a658u

#define MAX_CPUS 8
#define RECORDS 512
#define EVENT_MAX 32

static ui_app app;
static ui_font *f_mono, *f_bold, *f_small, *f_big;
static emuru_trace_record rec[MAX_CPUS][RECORDS];
static int rec_count[MAX_CPUS];
static emuru_cpu_info cpu;
static int cpus = 1;
static int paused;
static uint64_t last_poll;

static const char *names[EVENT_MAX] = {
    [1] = "kernel_entry", [2] = "memory_ready", [3] = "interrupts_ready", [4] = "scheduler_ready",
    [5] = "ap_init_sent", [6] = "ap_trampoline", [7] = "ap_online", [8] = "smp_ready", [9] = "userspace_start",
    [10] = "keyboard_irq", [11] = "input_delivered", [12] = "glyph_queued", [13] = "glyph_visible",
    [14] = "task_wake", [15] = "task_switch", [16] = "deadline_miss", [17] = "phase_begin", [18] = "phase_end",
    [19] = "irq_enter", [20] = "irq_exit", [21] = "syscall_enter", [22] = "syscall_exit", [23] = "ctx_begin",
    [24] = "ctx_end", [25] = "cmd_begin", [26] = "cmd_end", [27] = "compose_begin", [28] = "compose_end",
    [29] = "gpu_submit", [30] = "gpu_fence", [31] = "input_wake",
};

static uint32_t event_color(int e) {
    if (e == 19 || e == 20 || e == 10) return 0xffd8a658;          /* interrupts */
    if (e == 21 || e == 22) return 0xff5fb8a7;                      /* syscalls */
    if (e == 14 || e == 15 || (e >= 23 && e <= 24)) return 0xff6f9be0;   /* scheduler */
    if (e >= 25 && e <= 30) return 0xffd36fa8;                      /* gpu / compositor */
    if (e == 16) return 0xffe06c5b;                                  /* deadline miss */
    return 0xff8a929b;
}

static void poll(void) {
    uint64_t now = emuru_time_us();
    if (!cpu.brand[0]) {
        emuru_system_cpu(&cpu);
        emuru_system_info si;
        if (!emuru_system_query(&si) && si.cpus) cpus = si.cpus > MAX_CPUS ? MAX_CPUS : (int)si.cpus;
    }
    /* Paused means frozen: the captured rings are kept and re-drawn as-is. */
    if (paused || (last_poll && now - last_poll < 250000)) return;
    last_poll = now;
    for (int c = 0; c < cpus; ++c) {
        long n = emuru_system_trace(c, rec[c], RECORDS);
        rec_count[c] = n > 0 ? (int)n : 0;
    }
}

static const struct { const char *name; uint32_t color; } legend[] = {
    { "irq", 0xffd8a658 }, { "syscall", 0xff5fb8a7 }, { "sched", 0xff6f9be0 },
    { "gpu", 0xffd36fa8 }, { "miss", 0xffe06c5b }, { "other", 0xff8a929b },
};

static void format_time(char *out, size_t n, double us) {
    if (us >= 1000000.0) snprintf(out, n, "%.2f s", us / 1000000.0);
    else if (us >= 1000.0) snprintf(out, n, "%.1f ms", us / 1000.0);
    else snprintf(out, n, "%.0f us", us);
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind == EMURU_EVENT_KEY && e->value == 1 && e->code == EMURU_KEY_SPACE) paused = !paused;
}

static void draw(ui_app *a, ui_gfx *g) {
    poll();
    float W = (float)a->width, H = (float)a->height;
    ui_fill(g, 0, 0, W, H, BG);
    float mx = W < 700 ? 16.0f : 24.0f;
    float x = mx, y = 16, avail = W - 2 * mx;
    char line[128];

    ui_text(g, f_big, x, y, TEXT, "scope");
    float tw = ui_text_width(f_big, "scope");
    ui_rect pause_r = { W - mx - 96, y, 96, 30 };
    if (ui_button(a, g, 7, pause_r, paused ? "resume" : "pause", !paused)) paused = !paused;
    const char *sub = paused ? "PAUSED \xc2\xb7 frozen capture" : "kernel trace \xc2\xb7 newest 512 events per cpu";
    float sw = ui_text_width(f_mono, sub);
    if (x + tw + 24 + sw < pause_r.x - 12)
        ui_text(g, f_mono, x + tw + 24, y + 7, paused ? AMBER : DIM, sub);
    else if (paused)
        ui_text(g, f_small, pause_r.x - 12 - ui_text_width(f_small, "PAUSED"), y + 9, AMBER, "PAUSED");
    y += 44;

    /* Time window: newest record across all CPUs back to the newest first
     * record of any lane, so every lane covers the same span. */
    uint64_t newest = 0, span_start = 0;
    for (int c = 0; c < cpus; ++c) {
        if (!rec_count[c]) continue;
        uint64_t last = rec[c][rec_count[c] - 1].tsc;
        uint64_t first = rec[c][0].tsc;
        if (last > newest) newest = last;
        if (!span_start || first > span_start) span_start = first;
    }
    uint64_t mhz = cpu.tsc_mhz ? cpu.tsc_mhz : 1000;
    if (newest <= span_start) span_start = newest > mhz * 10000 ? newest - mhz * 10000 : 0;
    double span_us = (double)(newest - span_start) / (double)mhz;

    /* Legend: category swatches, wrapping on narrow windows. */
    {
        float lx0 = x, ly = y;
        for (int i = 0; i < 6; ++i) {
            float lw0 = ui_text_width(f_small, legend[i].name) + 26;
            if (lx0 > x && lx0 + lw0 > x + avail) { lx0 = x; ly += 18; }
            ui_fill(g, lx0, ly + 3, 10, 10, legend[i].color);
            ui_text(g, f_small, lx0 + 16, ly, DIM, legend[i].name);
            lx0 += lw0 + 8;
        }
        y = ly + 24;
    }

    /* Lane geometry: shrink lanes so the lanes and the table both fit. */
    float label_w = 62;
    float lx = x + label_w, lw = W - lx - mx;
    float table_min = H < 560 ? 96.0f : 150.0f;
    float lane_gap = 6;
    float lane_h = (H - y - table_min - 52) / cpus - lane_gap;
    if (lane_h > 46) lane_h = 46;
    if (lane_h < 20) lane_h = 20;
    int tiny = lane_h < 40;

    for (int c = 0; c < cpus; ++c) {
        float ly = y + c * (lane_h + lane_gap);
        ui_fill(g, lx, ly, lw, lane_h, PANEL);
        ui_border(g, lx, ly, lw, lane_h, 1, LINE);
        int inwin = 0;
        for (int i = 0; i < rec_count[c]; ++i) if (rec[c][i].tsc >= span_start) inwin++;
        snprintf(line, sizeof(line), "cpu%d", c);
        if (tiny) {
            ui_text_box(g, f_small, (ui_rect){ x, ly, label_w - 6, lane_h }, 0, TEXT, line);
        } else {
            ui_text(g, f_mono, x, ly + 5, TEXT, line);
            snprintf(line, sizeof(line), "%d ev", inwin);
            ui_text(g, f_small, x, ly + lane_h - 19, FAINT, line);
        }
        /* Faint vertical grid at quarters. */
        for (int q = 1; q < 4; ++q) ui_fill(g, lx + lw * q / 4, ly + 1, 1, lane_h - 2, 0xff1a2026);
        ui_clip_push(g, lx, ly, lw, lane_h);
        for (int i = 0; i < rec_count[c]; ++i) {
            if (rec[c][i].tsc < span_start) continue;
            float t = newest > span_start ? (float)(rec[c][i].tsc - span_start) / (float)(newest - span_start) : 0;
            float px = lx + 1 + t * (lw - 4);
            int e = rec[c][i].event;
            float frac = (e == 21 || e == 22) ? 0.55f : (e == 19 || e == 20) ? 0.85f : 0.35f;
            float hgt = (lane_h - 6) * frac;
            ui_fill(g, px, ly + lane_h - 3 - hgt, 2, hgt, event_color(e));
        }
        ui_clip_pop(g);
    }
    y += cpus * (lane_h + lane_gap);

    /* Time axis: nice-number ticks counted back from the newest event. */
    {
        ui_fill(g, lx, y, lw, 1, LINE);
        double span = span_us > 0 ? span_us : 1;
        double nice[] = { 1, 2, 5 };
        double step = 1;
        int target = (int)(lw / 110);
        if (target < 2) target = 2;
        for (double mag = 1; mag < 1e9; mag *= 10) {
            int done = 0;
            for (int k = 0; k < 3; ++k) {
                step = nice[k] * mag;
                if (span / step <= target) { done = 1; break; }
            }
            if (done) break;
        }
        for (double t = 0; t <= span + 0.001; t += step) {
            float px = lx + lw - 2 - (float)(t / span) * (lw - 4);
            ui_fill(g, px, y, 1, 5, DIM);
            if (t == 0) strcpy(line, "now");
            else { char tmp[32]; format_time(tmp, sizeof(tmp), t); snprintf(line, sizeof(line), "-%s", tmp); }
            float lw2 = ui_text_width(f_small, line);
            float tx = px - lw2 / 2;
            if (t == 0) tx = px - lw2 + 2;
            if (tx < lx) tx = lx;
            ui_text(g, f_small, tx, y + 7, t == 0 ? TEXT : FAINT, line);
        }
        y += 24;
    }
    {
        char span_s[32];
        format_time(span_s, sizeof(span_s), span_us);
        snprintf(line, sizeof(line), "window %s  \xc2\xb7  %d cpu%s  \xc2\xb7  %u MHz tsc", span_s, cpus, cpus == 1 ? "" : "s", cpu.tsc_mhz);
        ui_text(g, f_small, x, y, FAINT, line);
    }
    y += 26;

    /* Event table over the same window. */
    int counts[EVENT_MAX] = { 0 };
    for (int c = 0; c < cpus; ++c)
        for (int i = 0; i < rec_count[c]; ++i)
            if (rec[c][i].tsc >= span_start && rec[c][i].event < EVENT_MAX) counts[rec[c][i].event]++;
    ui_text(g, f_bold, x, y, AMBER, "EVENTS IN WINDOW");
    ui_fill(g, x, y + 24, avail, 1, LINE);
    y += 34;
    int max = 1, kinds = 0;
    for (int e = 1; e < EVENT_MAX; ++e) { if (counts[e] > max) max = counts[e]; if (counts[e]) kinds++; }
    float cwid = ui_text_width(f_mono, "0");
    float name_w = 18 * cwid;
    int cols = (int)(avail / (name_w + 200));
    if (cols < 1) cols = 1;
    if (cols > 3) cols = 3;
    float col_w = avail / cols;
    int rows = (int)((H - 10 - y) / 22);
    if (rows < 1) rows = 1;
    int placed = 0;
    for (int e = 1; e < EVENT_MAX; ++e) {
        if (!counts[e]) continue;
        int col = placed / rows, row = placed % rows;
        if (col >= cols) break;
        float rx = x + col * col_w, ry = y + row * 22;
        float inner = col_w - (cols > 1 ? 18 : 0);
        ui_fill(g, rx, ry + 4, 10, 10, event_color(e));
        ui_text(g, f_mono, rx + 18, ry, TEXT, names[e] ? names[e] : "event");
        float bar_x = rx + 18 + name_w + 8;
        float bar_max = inner - (bar_x - rx) - 56;
        if (bar_max > 8) {
            float bw = bar_max * counts[e] / max;
            ui_fill(g, bar_x, ry + 5, bw > 1 ? bw : 1, 8, UI_ALPHA(event_color(e), 0xb0));
        }
        snprintf(line, sizeof(line), "%d", counts[e]);
        ui_text_box(g, f_mono, (ui_rect){ rx + inner - 52, ry, 52, 20 }, 2, DIM, line);
        placed++;
    }
    if (placed < kinds) {
        snprintf(line, sizeof(line), "+ %d more", kinds - placed);
        ui_text_box(g, f_small, (ui_rect){ x, H - 20, avail, 16 }, 2, FAINT, line);
    }
    a->redraw_interval_us = paused ? 500000 : 250000;
}

int main(void) {
    if (ui_app_init(&app, "Scope", 1000, 680, 560, 380, EMURU_WINDOW_RESIZABLE)) return 1;
    ui_theme_remap(2);
    f_mono = ui_font_get("mono", 14);
    f_bold = ui_font_get("mono-bold", 14);
    f_small = ui_font_get("mono", 12);
    f_big = ui_font_get("mono-bold", 26);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
