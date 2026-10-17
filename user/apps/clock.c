/* Clock — the time, a stopwatch with laps, and a countdown timer.
 *
 * Tabs: Clock (an analog face with a sweeping second hand and the date),
 * Stopwatch (start/stop/lap/reset, laps listed newest first) and Timer
 * (presets plus +1 min / -1 min, flashes when it reaches zero). The face is
 * drawn with libui primitives; the window repaints at 60 Hz only while a hand
 * is moving or a stopwatch or timer is running.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <emuru/object.h>
#include "kit.h"

#define TAB_H 44
#define MAX_LAPS 64

static ui_app app;
static int tab;
static ui_font *f_big, *f_mid, *f_small, *f_mono_big;
/* stopwatch */
static int sw_running;
static uint64_t sw_start, sw_accum, laps[MAX_LAPS];
static int lap_count;
/* timer */
static int tm_running, tm_done;
static uint64_t tm_total = 5 * 60 * 1000000ull, tm_end, tm_left = 5 * 60 * 1000000ull;

static uint64_t sw_elapsed(void) { return sw_accum + (sw_running ? emuru_time_us() - sw_start : 0); }

static void fmt_duration(uint64_t us, char *out, size_t n, int centis) {
    uint64_t s = us / 1000000, cs = (us / 10000) % 100;
    if (s >= 3600) snprintf(out, n, "%llu:%02llu:%02llu", (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60));
    else if (centis) snprintf(out, n, "%02llu:%02llu.%02llu", (unsigned long long)(s / 60), (unsigned long long)(s % 60), (unsigned long long)cs);
    else snprintf(out, n, "%02llu:%02llu", (unsigned long long)(s / 60), (unsigned long long)(s % 60));
}

static void hand(ui_gfx *g, float cx, float cy, float angle, float length, float tail, float width, uint32_t color) {
    float sx = sinf(angle), cy_ = -cosf(angle);
    ui_line(g, cx - sx * tail, cy - cy_ * tail, cx + sx * length, cy + cy_ * length, width, color);
}

static void draw_clock(ui_app *a, ui_gfx *g, float w, float h) {
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    float r = kit_minf(w, h - TAB_H - 120) * 0.40f;
    if (r < 60) r = 60;
    float cx = w * 0.5f, cy = TAB_H + 40 + r;
    /* Sub-second motion for the sweep. */
    float frac = (float)(emuru_time_us() % 1000000) / 1e6f;
    float sec = tm->tm_sec + frac, min = tm->tm_min + sec / 60.0f, hour = (tm->tm_hour % 12) + min / 60.0f;
    ui_shadow(g, cx - r, cy - r + 10, r * 2, r * 2, r, 30, 0x40000000);
    ui_circle(g, cx, cy, r + 2, K.border);
    ui_circle(g, cx, cy, r, K.surface);
    for (int i = 0; i < 60; ++i) {
        float a6 = i * 6.2831853f / 60.0f, outer = r - 10, inner = r - (i % 5 ? 18 : 30);
        ui_line(g, cx + sinf(a6) * inner, cy - cosf(a6) * inner, cx + sinf(a6) * outer, cy - cosf(a6) * outer,
                i % 5 ? 1.5f : 4.0f, i % 5 ? K.dim : K.text);
    }
    for (int i = 1; i <= 12; ++i) {
        float a6 = i * 6.2831853f / 12.0f, rr = r - 56;
        char n[4];
        snprintf(n, sizeof(n), "%d", i);
        ui_text_box(g, f_mid, (ui_rect){ cx + sinf(a6) * rr - 30, cy - cosf(a6) * rr - 20, 60, 40 }, 1, K.text, n);
    }
    hand(g, cx, cy, hour * 6.2831853f / 12.0f, r * 0.50f, r * 0.08f, 9, K.text);
    hand(g, cx, cy, min * 6.2831853f / 60.0f, r * 0.74f, r * 0.10f, 6, K.text);
    hand(g, cx, cy, sec * 6.2831853f / 60.0f, r * 0.84f, r * 0.18f, 2.5f, K.accent);
    ui_circle(g, cx, cy, 9, K.accent);
    ui_circle(g, cx, cy, 4, K.surface);
    char digital[32], date[64];
    strftime(digital, sizeof(digital), "%H:%M:%S", tm);
    strftime(date, sizeof(date), "%A, %d %B %Y", tm);
    ui_text_box(g, f_mid, (ui_rect){ 0, cy + r + 24, w, 36 }, 1, K.text, digital);
    ui_text_box(g, f_small, (ui_rect){ 0, cy + r + 60, w, 24 }, 1, K.dim, date);
    a->animating = 1;
}

static void draw_stopwatch(ui_app *a, ui_gfx *g, float w, float h) {
    char text[32];
    fmt_duration(sw_elapsed(), text, sizeof(text), 1);
    ui_text_box(g, f_mono_big, (ui_rect){ 0, TAB_H + 40, w, 110 }, 1, K.text, text);
    float bw = 132, by = TAB_H + 170, gap = 16, total = bw * 3 + gap * 2, bx = (w - total) * 0.5f;
    if (kit_button(a, g, 100, (ui_rect){ bx, by, bw, 44 }, sw_running ? "Stop" : "Start", KIT_PRIMARY)) {
        if (sw_running) { sw_accum += emuru_time_us() - sw_start; sw_running = 0; }
        else { sw_start = emuru_time_us(); sw_running = 1; }
    }
    if (kit_button_ex(a, g, 101, (ui_rect){ bx + bw + gap, by, bw, 44 }, "Lap", 0, KIT_BUTTON, sw_running, 0) && lap_count < MAX_LAPS)
        laps[lap_count++] = sw_elapsed();
    if (kit_button_ex(a, g, 102, (ui_rect){ bx + 2 * (bw + gap), by, bw, 44 }, "Reset", 0, KIT_BUTTON,
                      !sw_running && (sw_accum || lap_count), 0)) {
        sw_accum = 0;
        lap_count = 0;
    }
    float y = by + 72, col = kit_minf(w - 2 * KIT_PAD, 520), x = (w - col) * 0.5f;
    for (int i = lap_count - 1; i >= 0 && y + 36 < h; --i) {
        char split[32], total_text[32], label[16];
        fmt_duration(laps[i] - (i ? laps[i - 1] : 0), split, sizeof(split), 1);
        fmt_duration(laps[i], total_text, sizeof(total_text), 1);
        snprintf(label, sizeof(label), "Lap %d", i + 1);
        kit_row_bg(g, (ui_rect){ x, y, col, 36 }, 0, 0, i & 1);
        ui_text_box(g, K.body, (ui_rect){ x + 12, y, 120, 36 }, 0, K.dim, label);
        ui_text_box(g, K.mono, (ui_rect){ x, y, col * 0.62f, 36 }, 2, K.text, split);
        ui_text_box(g, K.mono, (ui_rect){ x, y, col - 12, 36 }, 2, K.dim, total_text);
        y += 36;
    }
    a->animating = sw_running;
}

/* Runs every frame on every tab (and while hidden), so the timer ends on
 * time and announces itself wherever the window is. */
static void timer_tick(void) {
    if (!tm_running) return;
    uint64_t now = emuru_time_us();
    tm_left = tm_end > now ? tm_end - now : 0;
    if (tm_left) return;
    tm_running = 0;
    tm_done = 1;
    char body[48];
    uint64_t minutes = tm_total / 60000000ull;
    snprintf(body, sizeof(body), "Your %llu min timer is done", (unsigned long long)(minutes ? minutes : 1));
    ui_notify("Clock", "Time's up", body);
}

static void draw_timer(ui_app *a, ui_gfx *g, float w, float h) {
    (void)h;
    uint64_t now = emuru_time_us();
    float r = 120, cx = w * 0.5f, cy = TAB_H + 40 + r;
    float progress = tm_total ? (float)tm_left / (float)tm_total : 0;
    /* A ring that empties as time runs out. */
    int segments = 120;
    for (int i = 0; i < segments; ++i) {
        float a0 = i * 6.2831853f / segments;
        uint32_t c = (float)i / segments < progress ? K.accent : K.border;
        if (tm_done && (now / 400000) % 2) c = K.danger;
        ui_line(g, cx + sinf(a0) * (r - 8), cy - cosf(a0) * (r - 8), cx + sinf(a0) * r, cy - cosf(a0) * r, 4, c);
    }
    char text[32];
    fmt_duration(tm_left + (tm_running ? 999999 : 0), text, sizeof(text), 0);
    ui_text_box(g, f_big, (ui_rect){ cx - r, cy - 40, r * 2, 80 }, 1, tm_done ? K.danger : K.text, tm_done ? "Done" : text);
    float by = cy + r + 32, bw = 112, gap = 12;
    static const struct { const char *label; uint64_t minutes; } presets[] = { { "1 min", 1 }, { "5 min", 5 }, { "10 min", 10 }, { "25 min", 25 } };
    float total = 4 * bw + 3 * gap, bx = (w - total) * 0.5f;
    for (int i = 0; i < 4; ++i)
        if (kit_button_ex(a, g, 200 + (uintptr_t)i, (ui_rect){ bx + i * (bw + gap), by, bw, 40 }, presets[i].label, 0, KIT_BUTTON, !tm_running, 0)) {
            tm_total = tm_left = presets[i].minutes * 60 * 1000000ull;
            tm_done = 0;
        }
    by += 56;
    bx = (w - (3 * bw + 2 * gap)) * 0.5f;
    if (kit_button_ex(a, g, 210, (ui_rect){ bx, by, bw, 44 }, "- 1 min", 0, KIT_BUTTON, tm_left > 60000000ull, 0)) {
        tm_left -= 60000000ull; tm_end -= 60000000ull; if (tm_total > tm_left && !tm_running) tm_total = tm_left;
    }
    if (kit_button(a, g, 211, (ui_rect){ bx + bw + gap, by, bw, 44 }, tm_running ? "Pause" : tm_done ? "Reset" : "Start", KIT_PRIMARY)) {
        if (tm_done) { tm_done = 0; tm_left = tm_total; }
        else if (tm_running) { tm_running = 0; }
        else if (tm_left) { tm_end = now + tm_left; tm_running = 1; }
    }
    if (kit_button(a, g, 212, (ui_rect){ bx + 2 * (bw + gap), by, bw, 44 }, "+ 1 min", KIT_BUTTON)) {
        tm_left += 60000000ull; tm_end += 60000000ull; if (tm_left > tm_total) tm_total = tm_left; tm_done = 0;
    }
    a->animating = tm_running;
    a->redraw_interval_us = tm_done ? 200000 : 0;
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    timer_tick();
    ui_fill(g, 0, 0, w, h, K.bg);
    ui_fill(g, 0, 0, w, TAB_H, K.panel);
    ui_fill(g, 0, TAB_H - 1, w, 1, K.border);
    static const char *tabs[] = { "Clock", "Stopwatch", "Timer" };
    float tw = kit_minf(150, w / 3);
    for (int i = 0; i < 3; ++i) {
        ui_rect r = { (w - tw * 3) * 0.5f + i * tw, 0, tw, TAB_H - 1 };
        int over = ui_inside(a, r);
        if (over && tab != i) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
        if (over && a->mouse_pressed) tab = i;
        ui_text_box(g, tab == i ? K.bold : K.body, r, 1, tab == i ? K.text : K.dim, tabs[i]);
        if (tab == i) ui_fill(g, r.x + 16, r.y + r.h - 2, r.w - 32, 2, K.accent);
    }
    a->redraw_interval_us = 0;
    if (tab == 0) draw_clock(a, g, w, h);
    else if (tab == 1) draw_stopwatch(a, g, w, h);
    else draw_timer(a, g, w, h);
    /* A finished timer keeps signalling from any tab. */
    if (tm_done && tab != 2) a->redraw_interval_us = 400000;
    if (tm_running && tab != 2) a->redraw_interval_us = 250000;
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || e->value != 1) return;
    if (e->code == EMURU_KEY_SPACE && tab == 1) {
        if (sw_running) { sw_accum += emuru_time_us() - sw_start; sw_running = 0; }
        else { sw_start = emuru_time_us(); sw_running = 1; }
    }
    if (e->code == 38 /* L */ && tab == 1 && sw_running && lap_count < MAX_LAPS) laps[lap_count++] = sw_elapsed();
    if (e->code == EMURU_KEY_TAB) tab = (tab + 1) % 3;
}

int main(void) {
    if (ui_app_init(&app, "Clock", 720, 760, 420, 520, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    f_big = ui_font_get("display", 56);
    f_mid = ui_font_get("ui-bold", 26);
    f_small = ui_font_get("ui", 15);
    f_mono_big = ui_font_get("mono", 72);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
