/* Photos — look at pictures, step through a folder, set a wallpaper.
 *
 *   photos [FILE]     opens FILE (and its folder); with no argument, your
 *                     Pictures followed by the built-in wallpapers
 *
 * Reads PPM (P6, what Paint saves) and EIMG (.img, the system's wallpaper
 * and asset format). Wheel zooms around the pointer, drag pans, double-click
 * toggles fit / 100 %, Left/Right (or the arrows) step, F fits, 1 is 100 %.
 * "Set as wallpaper" writes the shared desktop setting every rice follows;
 * a PPM is converted to EIMG in ~/.config first. Only the picture on screen
 * is kept in memory.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include "kit.h"
#include "../ui/desk.h"

#define MAX_FILES 256
#define BAR_H 52

static ui_app app;
static char files[MAX_FILES][160];
static int file_count, current = -1;
static rl_image_info image;
static int have_image;
static uint32_t img_w, img_h;
static char status[160];
static float zoom = 1, pan_x, pan_y;
static int fit = 1, dragging, drag_x, drag_y;
static float drag_px, drag_py;

static int has_ext(const char *name, const char *ext) {
    const char *dot = strrchr(name, '.');
    return dot && !emuru_strcasecmp(dot + 1, ext);
}
static int viewable(const char *name) {
    /* Settings' wallpaper thumbnails are assets, not pictures. */
    if (!strncmp(name, "thumb-", 6)) return 0;
    return has_ext(name, "ppm") || has_ext(name, "img");
}

static void add_folder(const char *dir, const char *prefix) {
    static emuru_entry entries[MAX_FILES];
    long n = emuru_namespace_list(emuru_root_namespace(), dir, entries, MAX_FILES);
    for (long i = 0; i < n && file_count < MAX_FILES; ++i) {
        if (entries[i].kind != EMURU_ENTRY_FILE || !viewable(entries[i].name)) continue;
        if (prefix && strncmp(entries[i].name, prefix, strlen(prefix))) continue;
        snprintf(files[file_count++], sizeof(files[0]), "%s/%s", dir, entries[i].name);
    }
}

/* Reads `count` bytes at `offset` in chunks (one large read may be capped). */
static int read_all(emuru_file f, uint64_t offset, void *out, size_t count) {
    size_t got = 0;
    while (got < count) {
        size_t want = count - got > 65536 ? 65536 : count - got;
        long r = emuru_file_read(f, offset + got, (char *)out + got, want);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static void drop_image(void) {
    if (have_image) rl_destroy(image.handle);
    have_image = 0;
}

static int load(int index) {
    drop_image();
    current = index;
    const char *path = files[index];
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) {
        snprintf(status, sizeof(status), "Cannot open %s", path);
        return -1;
    }
    unsigned char head[64];
    long got = emuru_file_read(f, 0, head, sizeof(head));
    if (got >= 12 && (!memcmp(head, "EIMG", 4) || !memcmp(head, "qoif", 4))) {
        emuru_object_close(f.token);
        int qoi = !memcmp(head, "qoif", 4);
        if (ui_image_read(path, &image, 0, 0, 8192)) {
            snprintf(status, sizeof(status), "Cannot read %s", path);
            return -1;
        }
        have_image = 1;
        img_w = image.width;
        img_h = image.height;
        fit = 1;
        pan_x = pan_y = 0;
        snprintf(status, sizeof(status), "%u \xc3\x97 %u  \xc2\xb7  %s", img_w, img_h, qoi ? "QOI" : "EIMG");
        return 0;
    }
    uint32_t w = 0, h = 0;
    uint64_t data_at = 0;
    int ppm = 0;
    if (got >= 12 && !memcmp(head, "EIMG", 4)) {
        memcpy(&w, head + 4, 4);
        memcpy(&h, head + 8, 4);
        data_at = 12;
    } else if (got >= 8 && head[0] == 'P' && head[1] == '6') {
        int field[3] = { 0, 0, 0 }, k = 0;
        long i = 2;
        while (k < 3 && i < got) {
            if (head[i] == '#') { while (i < got && head[i] != '\n') i++; continue; }
            if (head[i] >= '0' && head[i] <= '9') {
                while (i < got && head[i] >= '0' && head[i] <= '9') field[k] = field[k] * 10 + (head[i++] - '0');
                k++;
            } else i++;
        }
        if (k == 3 && field[2] == 255) { w = (uint32_t)field[0]; h = (uint32_t)field[1]; data_at = (uint64_t)i + 1; ppm = 1; }
    }
    if (!w || !h || w > 8192 || h > 8192) {
        emuru_object_close(f.token);
        snprintf(status, sizeof(status), "Not a picture Photos can read");
        return -1;
    }
    if (rl_image_create(w, h, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &image)) {
        emuru_object_close(f.token);
        snprintf(status, sizeof(status), "Out of image memory (%ux%u)", w, h);
        return -1;
    }
    int ok = 0;
    if (ppm) {
        unsigned char *row = malloc((size_t)w * 3);
        for (uint32_t y = 0; row && y < h; ++y) {
            if (read_all(f, data_at + (uint64_t)y * w * 3, row, (size_t)w * 3)) { ok = -1; break; }
            uint8_t *dst = (uint8_t *)image.pixels + (size_t)y * image.stride;
            for (uint32_t x = 0; x < w; ++x) {
                dst[x * 4 + 0] = row[x * 3 + 2];
                dst[x * 4 + 1] = row[x * 3 + 1];
                dst[x * 4 + 2] = row[x * 3 + 0];
                dst[x * 4 + 3] = 255;
            }
        }
        free(row);
    } else {
        for (uint32_t y = 0; y < h; ++y)
            if (read_all(f, data_at + (uint64_t)y * w * 4, (uint8_t *)image.pixels + (size_t)y * image.stride, (size_t)w * 4)) { ok = -1; break; }
    }
    emuru_object_close(f.token);
    rl_upload(image.handle, 0, 0, 0, 0);
    have_image = 1;
    img_w = w;
    img_h = h;
    fit = 1;
    pan_x = pan_y = 0;
    const char *name = strrchr(path, '/');
    if (!ok) snprintf(status, sizeof(status), "%u \xc3\x97 %u  \xc2\xb7  %s", w, h, ppm ? "PPM" : "EIMG");
    else snprintf(status, sizeof(status), "%s is truncated", name ? name + 1 : path);
    return 0;
}

static void step(int delta) {
    if (file_count < 2) return;
    load((current + delta + file_count) % file_count);
}

/* EIMG paths are used as they are; a PPM is written out as EIMG first. */
static void set_wallpaper(void) {
    if (!have_image) return;
    char target[200];
    const char *path = files[current];
    if (has_ext(path, "img")) {
        snprintf(target, sizeof(target), "%s", path);
    } else {
        const char *name = strrchr(path, '/');
        char config[160];
        ui_home_path(config, sizeof(config), ".config");
        emuru_namespace_create_directory(emuru_root_namespace(), config);
        snprintf(target, sizeof(target), "%s/wallpaper-%.*s.img", config, (int)(strlen(name + 1) - 4), name + 1);
        emuru_file f;
        if (emuru_namespace_open(emuru_root_namespace(), target,
                                 EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) {
            snprintf(status, sizeof(status), "Cannot write %s", target);
            return;
        }
        unsigned char head[12] = { 'E', 'I', 'M', 'G' };
        memcpy(head + 4, &img_w, 4);
        memcpy(head + 8, &img_h, 4);
        long w = emuru_file_write(f, 0, head, 12);
        for (uint32_t y = 0; w >= 0 && y < img_h; ++y)
            w = emuru_file_write(f, 12 + (uint64_t)y * img_w * 4, (uint8_t *)image.pixels + (size_t)y * image.stride, (size_t)img_w * 4);
        emuru_object_close(f.token);
        if (w < 0) { snprintf(status, sizeof(status), "Writing the wallpaper failed"); return; }
    }
    desk_settings s;
    desk_settings_load(&s, 0);
    snprintf(s.wallpaper, sizeof(s.wallpaper), "%s", target);
    if (desk_settings_save(&s)) { snprintf(status, sizeof(status), "Could not save the desktop setting"); return; }
    snprintf(status, sizeof(status), "Wallpaper set: every rice picks it up in a moment");
}

/* Photos is the viewer for .ppm; Paint, started with the file, edits it. */
static void edit_in_paint(void) {
    static desk_app apps[DESK_MAX_APPS];
    int n = desk_apps_load(apps, DESK_MAX_APPS);
    for (int i = 0; i < n; ++i)
        if (!strcmp(apps[i].command, "paint")) {
            emuru_process p;
            if (desk_launch(&apps[i], files[current], &p) >= 0) {
                emuru_object_close(p.output.token);
                if (p.control) emuru_object_close(p.control);
                snprintf(status, sizeof(status), "Opened in Paint");
            }
        }
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    ui_fill(g, 0, 0, w, h, K.dark ? 0xff0b0c0e : K.panel);
    ui_rect view = { 0, BAR_H, w, h - BAR_H - 28 };

    if (have_image) {
        float fit_zoom = kit_minf(view.w / img_w, view.h / img_h);
        /* Fit shrinks large pictures to the window; small ones stay at 100 %. */
        if (fit) { zoom = kit_minf(fit_zoom, 1.0f); pan_x = pan_y = 0; }
        /* Wheel: zoom around the pointer. */
        if (a->wheel && ui_inside(a, view)) {
            float old = zoom;
            zoom = kit_clampf(zoom * powf(1.18f, (float)a->wheel), 0.05f, 16.0f);
            float mx = a->mouse_x - (view.x + view.w * 0.5f + pan_x), my = a->mouse_y - (view.y + view.h * 0.5f + pan_y);
            pan_x -= mx * (zoom / old - 1);
            pan_y -= my * (zoom / old - 1);
            fit = 0;
        }
        if (a->mouse_pressed && ui_inside(a, view)) {
            if (a->double_click) {
                if (fit) { fit = 0; zoom = 1; pan_x = pan_y = 0; } else fit = 1;
            } else { dragging = 1; drag_x = a->mouse_x; drag_y = a->mouse_y; drag_px = pan_x; drag_py = pan_y; }
        }
        if (dragging) {
            if (a->mouse_down) { pan_x = drag_px + (a->mouse_x - drag_x); pan_y = drag_py + (a->mouse_y - drag_y); if (a->mouse_x != drag_x || a->mouse_y != drag_y) fit = 0; }
            else dragging = 0;
        }
        float dw = img_w * zoom, dh = img_h * zoom;
        float dx = view.x + (view.w - dw) * 0.5f + pan_x, dy = view.y + (view.h - dh) * 0.5f + pan_y;
        ui_clip_push(g, view.x, view.y, view.w, view.h);
        ui_shadow(g, dx, dy + 8, dw, dh, 4, 28, 0x80000000);
        ui_image(g, image.handle, (float)img_w, (float)img_h, (ui_rect){ 0, 0, (float)img_w, (float)img_h },
                 (ui_rect){ dx, dy, dw, dh }, 0xffffffff);
        ui_clip_pop(g);
    } else {
        ui_text_box(g, K.title, view, 1, K.dim, file_count ? "Cannot show this picture" : "No pictures yet");
        if (!file_count)
            ui_text_box(g, K.body, (ui_rect){ view.x, view.y + view.h / 2 + 20, view.w, 24 }, 1, K.dim,
                        "Pictures saved from Paint appear here.");
    }

    /* Top bar */
    ui_fill(g, 0, 0, w, BAR_H, K.panel);
    ui_fill(g, 0, BAR_H - 1, w, 1, K.border);
    float x = 10;
    if (kit_icon_button(a, g, 1, (ui_rect){ x, 10, 32, 32 }, ICON_BACK, file_count > 1, 0)) step(-1);
    x += 36;
    if (kit_icon_button(a, g, 2, (ui_rect){ x, 10, 32, 32 }, ICON_FORWARD, file_count > 1, 0)) step(1);
    x += 44;
    char title[96] = "Photos";
    if (current >= 0) {
        const char *name = strrchr(files[current], '/');
        snprintf(title, sizeof(title), "%s", name ? name + 1 : files[current]);
    }
    float right = w - 10;
    float bw = 184;
    if (kit_button_ex(a, g, 3, (ui_rect){ right - bw, 10, bw, 32 }, "Set as wallpaper", ICON_DESKTOP, KIT_PRIMARY, have_image, 0))
        set_wallpaper();
    right -= bw + 8;
    if (current >= 0 && has_ext(files[current], "ppm")) {
        if (kit_button_ex(a, g, 4, (ui_rect){ right - 84, 10, 84, 32 }, "Edit", ICON_BRUSH, KIT_BUTTON, 1, 0)) edit_in_paint();
        right -= 92;
    }
    if (kit_button_ex(a, g, 5, (ui_rect){ right - 72, 10, 72, 32 }, fit ? "100%" : "Fit", 0, KIT_BUTTON, have_image, 0)) {
        if (fit) { fit = 0; zoom = 1; pan_x = pan_y = 0; } else fit = 1;
    }
    right -= 80;
    kit_label(g, K.bold, (ui_rect){ x, 0, right - x - 8, BAR_H }, 0, K.text, title);

    /* Status line */
    ui_fill(g, 0, h - 28, w, 28, K.panel);
    char where[48] = "";
    if (file_count) snprintf(where, sizeof(where), "%d of %d  \xc2\xb7  %d%%", current + 1, file_count, (int)(zoom * 100 + 0.5f));
    ui_text_box(g, K.small, (ui_rect){ 12, h - 28, w * 0.6f, 28 }, 0, K.dim, status);
    ui_text_box(g, K.small, (ui_rect){ 0, h - 28, w - 12, 28 }, 2, K.dim, where);
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    if (e->code == EMURU_KEY_LEFT) step(-1);
    else if (e->code == EMURU_KEY_RIGHT || e->code == EMURU_KEY_SPACE) step(1);
    else if (emuru_key_text(e->code, 0) == 'f') fit = 1;
    else if (emuru_key_text(e->code, 0) == '1') { fit = 0; zoom = 1; pan_x = pan_y = 0; }
}

int main(int argc, char **argv) {
    if (ui_app_init(&app, "Photos", 1100, 760, 420, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    int start = 0;
    if (argc > 1 && argv[1][0] == '/') {
        char dir[160];
        snprintf(dir, sizeof(dir), "%s", argv[1]);
        char *slash = strrchr(dir, '/');
        if (slash == dir) dir[1] = 0; else *slash = 0;
        add_folder(dir, 0);
        for (int i = 0; i < file_count; ++i) if (!strcmp(files[i], argv[1])) start = i;
        if (!file_count) snprintf(files[file_count++], sizeof(files[0]), "%s", argv[1]);
    } else {
        char pictures[160];
        ui_home_path(pictures, sizeof(pictures), "Pictures");
        add_folder(pictures, 0);
        add_folder("/system/assets", "wall-");
    }
    if (file_count) load(start);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
