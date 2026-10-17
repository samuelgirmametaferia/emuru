/* Video — plays EMURVID1 (.emv) clips on the GPU: frames are expanded from
 * RGB565 into a GPU texture and drawn as one linear-filtered quad.
 * Controls: play/pause, restart, loop, drag-to-seek bar with a hover preview,
 * and a picker for the clips in ~/Videos and the shared samples.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <emuru/object.h>
#include "kit.h"

typedef struct __attribute__((packed)) {
    char magic[8];
    uint16_t width, height, fps, reserved;
    uint32_t frames, frame_bytes, r0, r1;
} emv_header;

#define CONTROLS_H 64
#define SHARED_VIDEOS "/home/system/Videos"   /* the sample clips the system installs */

static ui_app app;
static emuru_file file;
static emv_header header;
static rl_image_info texture;
static uint8_t *raw;
static int have_file, playing = 1, frame_index = -1, loop = 1;
static uint64_t started_us, play_offset_us;
static char name[96] = "No video";
static char list[32][192];          /* full paths */
static int list_count;
static char open_error[96];
static float list_scroll;

/* The player is natively dark in every rice. */
#define V_BG 0xff000000u
#define V_BAR 0xf2141414u
#define V_TEXT 0xffeeeeeeu
#define V_DIM 0xff9a9a9au
#define V_TRACK 0xff4a4a4au

/* Your ~/Videos, then the shared sample clips (when your home is not the
 * system's). */
static void scan_dir(const char *dir) {
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), dir, entries, 64);
    for (long i = 0; i < n && list_count < 32; ++i) {
        size_t len = strlen(entries[i].name);
        if (len > 4 && !strcmp(entries[i].name + len - 4, ".emv"))
            snprintf(list[list_count++], sizeof(list[0]), "%s/%s", dir, entries[i].name);
    }
}
static void scan(void) {
    char mine[160];
    ui_home_path(mine, sizeof(mine), "Videos");
    list_count = 0;
    scan_dir(mine);
    if (strcmp(mine, SHARED_VIDEOS)) scan_dir(SHARED_VIDEOS);
}

static uint64_t total_us(void) { return have_file && header.fps ? (uint64_t)header.frames * 1000000ull / header.fps : 0; }

static uint64_t position_us(void) {
    uint64_t p = playing ? emuru_time_us() - started_us + play_offset_us : play_offset_us;
    uint64_t total = total_us();
    return p > total ? total : p;
}

static int open_clip(const char *path) {
    if (have_file) emuru_object_close(file.token);
    have_file = 0;
    open_error[0] = 0;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &file) < 0) {
        snprintf(open_error, sizeof(open_error), "Cannot open %s", path);
        return -1;
    }
    if (emuru_file_read(file, 0, &header, sizeof(header)) != (long)sizeof(header) || memcmp(header.magic, "EMURVID1", 8) ||
        !header.width || !header.height || !header.fps || !header.frames) {
        emuru_object_close(file.token);
        snprintf(open_error, sizeof(open_error), "Not a valid .emv video");
        return -1;
    }
    if (texture.handle) { rl_destroy(texture.handle); texture.handle = 0; }
    if (rl_image_create(header.width, header.height, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &texture)) {
        emuru_object_close(file.token);
        snprintf(open_error, sizeof(open_error), "Out of GPU memory");
        return -1;
    }
    free(raw);
    raw = malloc(header.frame_bytes);
    have_file = 1;
    frame_index = -1;
    started_us = emuru_time_us();
    play_offset_us = 0;
    playing = 1;
    const char *base = strrchr(path, '/');
    snprintf(name, sizeof(name), "%s", base ? base + 1 : path);
    char title[128];
    snprintf(title, sizeof(title), "%s - Video", name);
    emuru_window_set_title(app.window, title);
    return 0;
}

static void close_clip(void) {
    if (have_file) emuru_object_close(file.token);
    have_file = 0;
    playing = 0;
    scan();
    emuru_window_set_title(app.window, "Video");
}

static void load_frame(int index) {
    if (!raw || emuru_file_read(file, sizeof(emv_header) + (uint64_t)index * header.frame_bytes, raw, header.frame_bytes) !=
        (long)header.frame_bytes) return;
    uint32_t *out = texture.pixels;
    const uint16_t *in = (const uint16_t *)raw;
    for (uint32_t i = 0; i < (uint32_t)header.width * header.height; ++i) {
        uint16_t p = in[i];
        uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
        r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
        out[i] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
    rl_upload(texture.handle, 0, 0, 0, 0);
    frame_index = index;
}

static void seek_to_us(int64_t us) {
    int64_t total = (int64_t)total_us();
    if (us < 0) us = 0;
    if (us > total) us = total;
    play_offset_us = (uint64_t)us;
    started_us = emuru_time_us();
}

static void toggle(void) {
    if (!have_file) return;
    if (playing) { play_offset_us = position_us(); playing = 0; return; }
    if (play_offset_us >= total_us()) play_offset_us = 0;      /* ended: play again from the start */
    started_us = emuru_time_us();
    playing = 1;
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value || !have_file) return;
    int64_t pos = (int64_t)position_us();
    if (e->code == EMURU_KEY_SPACE) toggle();
    else if (e->code == EMURU_KEY_LEFT) seek_to_us(pos - 2000000);
    else if (e->code == EMURU_KEY_RIGHT) seek_to_us(pos + 2000000);
    else if (e->code == EMURU_KEY_HOME) seek_to_us(0);
    else if (e->code == EMURU_KEY_END) seek_to_us((int64_t)total_us());
    else if (e->code == 38) loop = !loop;       /* L */
    else if (e->code == EMURU_KEY_ESC) close_clip();
}

static void fmt_time(uint64_t us, char *out, size_t n) {
    snprintf(out, n, "%lu:%02lu", (unsigned long)(us / 60000000), (unsigned long)(us / 1000000 % 60));
}

static int bar_button(ui_app *a, ui_gfx *g, uintptr_t id, ui_rect r, uint32_t icon, int on) {
    int over = ui_inside(a, r);
    int clicked = 0;
    if (over && a->mouse_pressed) a->active = id;
    if (a->active == id && a->mouse_released) { clicked = over; a->active = 0; }
    int pressed = a->active == id && a->mouse_down && over;
    if (pressed) ui_round(g, r.x, r.y, r.w, r.h, K.radius, 0x40ffffff);
    else if (over) ui_round(g, r.x, r.y, r.w, r.h, K.radius, 0x24ffffff);
    ui_icon(g, K.icons, icon, r, on ? K.accent : V_TEXT);
    return clicked;
}

static void draw_player(ui_app *a, ui_gfx *g, float w, float h) {
    uint64_t total = total_us();
    uint64_t pos = position_us();
    if (playing && pos >= total) {
        if (loop) { seek_to_us(0); pos = 0; }
        else { play_offset_us = total; playing = 0; pos = total; }
    }
    int index = total ? (int)(pos * header.fps / 1000000ull) : 0;
    if (index >= (int)header.frames) index = (int)header.frames - 1;
    if (index != frame_index) load_frame(index);
    float vh = h - CONTROLS_H;
    float s = fminf(w / header.width, vh / header.height);
    float dw = header.width * s, dh = header.height * s;
    ui_image(g, texture.handle, (float)header.width, (float)header.height,
             (ui_rect){ 0, 0, (float)header.width, (float)header.height },
             (ui_rect){ floorf((w - dw) / 2), floorf((vh - dh) / 2), dw, dh }, 0xffffffff);
    /* Click the picture to play/pause. */
    int in_video = a->mouse_y < vh && a->active == 0;
    if (in_video && a->mouse_pressed) a->active = 79;
    if (a->active == 79 && a->mouse_released) { a->active = 0; if (a->mouse_y < vh) toggle(); }
    if (!playing && pos < total)
        ui_icon(g, ui_font_get("icons", 48), ICON_PLAY_CIRCLE, (ui_rect){ w / 2 - 40, vh / 2 - 40, 80, 80 }, 0xb0ffffff);

    /* ---- controls ---- */
    float cy = h - CONTROLS_H;
    ui_fill(g, 0, cy, w, CONTROLS_H, V_BAR);
    ui_rect bar = { KIT_PAD, cy + 12, w - 2 * KIT_PAD, 4 };
    float frac = total ? (float)pos / (float)total : 0;
    ui_rect hit = { bar.x - 6, cy, bar.w + 12, 28 };
    int over_bar = ui_inside(a, hit) && a->active != 79;
    if (over_bar && a->mouse_pressed) a->active = 77;
    int scrubbing = a->active == 77;
    if (scrubbing && a->mouse_down) {
        float t = kit_clampf((a->mouse_x - bar.x) / bar.w, 0, 1);
        seek_to_us((int64_t)(t * (float)total));
        frac = t;
    }
    float thick = (over_bar || scrubbing) ? 6 : 4;
    ui_round(g, bar.x, bar.y + 2 - thick / 2, bar.w, thick, thick / 2, V_TRACK);
    ui_round(g, bar.x, bar.y + 2 - thick / 2, bar.w * frac, thick, thick / 2, K.accent);
    ui_circle(g, bar.x + bar.w * frac, bar.y + 2, (over_bar || scrubbing) ? 8 : 6, 0xffffffff);
    if (over_bar || scrubbing) {                  /* time under the pointer */
        float t = kit_clampf((a->mouse_x - bar.x) / bar.w, 0, 1);
        char tip[16];
        fmt_time((uint64_t)(t * (float)total), tip, sizeof(tip));
        float tw = ui_text_width(K.small, tip) + 12;
        float tx = kit_clampf(a->mouse_x - tw / 2, 4, w - tw - 4);
        ui_round(g, tx, cy - 28, tw, 22, K.radius, 0xf0202020);
        ui_text_box(g, K.small, (ui_rect){ tx, cy - 28, tw, 22 }, 1, V_TEXT, tip);
    }
    float by = cy + 24, x = 8;
    if (bar_button(a, g, 70, (ui_rect){ x, by, 40, 32 }, playing ? ICON_PAUSE : ICON_PLAY, 0)) toggle();
    x += 44;
    if (bar_button(a, g, 71, (ui_rect){ x, by, 40, 32 }, ICON_PREVIOUS, 0)) seek_to_us(0);
    x += 44;
    if (bar_button(a, g, 72, (ui_rect){ x, by, 40, 32 }, ICON_REFRESH, loop)) loop = !loop;
    x += 48;
    char t0[16], t1[16], t[40];
    fmt_time(pos, t0, sizeof(t0));
    fmt_time(total, t1, sizeof(t1));
    snprintf(t, sizeof(t), "%s / %s", t0, t1);
    ui_text_box(g, K.body, (ui_rect){ x, by, 112, 32 }, 0, V_TEXT, t);
    x += 120;
    if (bar_button(a, g, 73, (ui_rect){ w - 8 - 40, by, 40, 32 }, ICON_FOLDER_OPEN, 0)) close_clip();
    float right = w - 8 - 40 - 8;
    char info[64];
    snprintf(info, sizeof(info), "%ux%u \xc2\xb7 %u fps%s", header.width, header.height, header.fps, loop ? " \xc2\xb7 loop" : "");
    float iw = ui_text_width(K.small, info);
    if (right - iw - x > 120) {
        ui_text_box(g, K.small, (ui_rect){ right - iw, by, iw, 32 }, 2, V_DIM, info);
        right -= iw + 16;
    }
    if (right - x > 80) kit_label(g, K.small, (ui_rect){ x, by, right - x, 32 }, 0, V_DIM, name);
    a->animating = 0;
    a->redraw_interval_us = (playing && !a->hidden) ? 1000000u / (header.fps ? header.fps : 12) : 0;
}

static void draw_picker(ui_app *a, ui_gfx *g, float w, float h) {
    ui_text_box(g, K.title, (ui_rect){ 0, 24, w, 48 }, 1, V_TEXT, "Open a video");
    float lw = kit_minf(480, w - 2 * KIT_PAD), lx = (w - lw) / 2, top = 88, view = h - top - KIT_PAD;
    if (open_error[0]) {
        ui_text_box(g, K.small, (ui_rect){ lx, top - 16, lw, 20 }, 0, K.danger, open_error);
    }
    if (!list_count) {
        ui_icon(g, ui_font_get("icons", 48), ICON_MOVIE, (ui_rect){ 0, top + 24, w, 56 }, 0xff555555);
        ui_text_box(g, K.body, (ui_rect){ 0, top + 88, w, 24 }, 1, V_DIM, "No .emv clips in ~/Videos");
        return;
    }
    float content = list_count * 48.0f;
    if (a->wheel) list_scroll -= a->wheel * 48;
    list_scroll = kit_clampf(list_scroll, 0, kit_maxf(0, content - view));
    ui_clip_push(g, lx, top, lw, view);
    for (int i = 0; i < list_count; ++i) {
        ui_rect r = { lx, top + i * 48.0f - list_scroll, lw, 40 };
        if (r.y + r.h < top || r.y > top + view) continue;
        int over = ui_inside(a, r) && a->mouse_y >= top && a->mouse_y < top + view;
        int down = over && a->mouse_down;
        ui_round(g, r.x, r.y, r.w, r.h, K.radius, down ? 0xff3a3a3a : over ? 0xff2a2a2a : 0xff1a1a1a);
        ui_icon(g, K.icons, ICON_MOVIE, (ui_rect){ r.x + 8, r.y, 32, r.h }, K.accent);
        kit_label(g, K.body, (ui_rect){ r.x + 48, r.y, r.w - 56, r.h }, 0, V_TEXT, strrchr(list[i], '/') + 1);
        if (over && a->mouse_pressed) {
            open_clip(list[i]);
        }
    }
    ui_clip_pop(g);
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    ui_fill(g, 0, 0, w, h, V_BG);
    if (have_file) draw_player(a, g, w, h);
    else { draw_picker(a, g, w, h); a->redraw_interval_us = 0; a->animating = 0; }
}

int main(int argc, char **argv) {
    if (ui_app_init(&app, "Video", 960, 600, 320, 240, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    scan();
    if (argc > 1 && argv[1][0] == '/') open_clip(argv[1]);
    else if (list_count) open_clip(list[0]);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
