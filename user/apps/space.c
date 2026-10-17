/* Space — where the disk space goes, as a map.
 *
 * Every rectangle is a file or folder, its area proportional to its size
 * (a squarified treemap: rectangles kept close to square so sizes compare at
 * a glance). Click a folder to go into it, the breadcrumb or Back to come
 * out, "Open in Files" to act on what you found. Hovering shows the full path
 * and size. Sizes are measured once per folder visit; Refresh re-measures.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include "kit.h"
#include "../ui/desk.h"

#define MAX_ITEMS 256
#define MAX_DEPTH 24
#define HEAD_H 96

typedef struct {
    char name[128];
    uint64_t size;
    int dir;
    int files;          /* files inside (folders) */
    ui_rect rect;
} item;

static ui_app app;
static char cwd[256] = "/";
static item items[MAX_ITEMS];
static int item_count;
static uint64_t total;
static int total_files;
static char status[160];
static uint64_t scanned_at_us;

static void join(char *out, size_t n, const char *dir, const char *name) {
    snprintf(out, n, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", name);
}

/* Bytes under `path` (files counted into *files), depth-limited. */
static uint64_t measure(const char *path, int depth, int *files) {
    if (depth > MAX_DEPTH) return 0;
    emuru_entry *entries = malloc(sizeof(emuru_entry) * MAX_ITEMS);
    if (!entries) return 0;
    long n = emuru_namespace_list(emuru_root_namespace(), path, entries, MAX_ITEMS);
    uint64_t sum = 0;
    for (long i = 0; i < n; ++i) {
        if (entries[i].kind == EMURU_ENTRY_DIRECTORY) {
            char child[256];
            join(child, sizeof(child), path, entries[i].name);
            sum += measure(child, depth + 1, files);
        } else {
            sum += entries[i].size;
            (*files)++;
        }
    }
    free(entries);
    return sum;
}

static int by_size(const void *a, const void *b) {
    const item *x = a, *y = b;
    return x->size < y->size ? 1 : x->size > y->size ? -1 : strcmp(x->name, y->name);
}

static void scan(void) {
    uint64_t start = emuru_time_us();
    static emuru_entry entries[MAX_ITEMS];
    long n = emuru_namespace_list(emuru_root_namespace(), cwd, entries, MAX_ITEMS);
    item_count = 0;
    total = 0;
    total_files = 0;
    for (long i = 0; i < n && item_count < MAX_ITEMS; ++i) {
        item *it = &items[item_count];
        memset(it, 0, sizeof(*it));
        emuru_strlcpy(it->name, entries[i].name, sizeof(it->name));
        if (entries[i].kind == EMURU_ENTRY_DIRECTORY) {
            char child[256];
            join(child, sizeof(child), cwd, it->name);
            it->dir = 1;
            it->size = measure(child, 1, &it->files);
        } else {
            it->size = entries[i].size;
            it->files = 1;
        }
        total += it->size;
        total_files += it->files;
        item_count++;
    }
    qsort(items, (size_t)item_count, sizeof(item), by_size);
    scanned_at_us = emuru_time_us() - start;
    if (n < 0) snprintf(status, sizeof(status), "Cannot read %s", cwd);
    else status[0] = 0;
}

static void go(const char *path) {
    emuru_strlcpy(cwd, path, sizeof(cwd));
    scan();
}

static void go_up(void) {
    if (!strcmp(cwd, "/")) return;
    char *slash = strrchr(cwd, '/');
    if (slash == cwd) cwd[1] = 0; else *slash = 0;
    scan();
}

/* ---- squarified layout (Bruls, Huizing, van Wijk) --------------------- */
static float worst(const float *areas, int count, float side) {
    float lo = 1e30f, hi = 0, sum = 0;
    for (int i = 0; i < count; ++i) { sum += areas[i]; lo = fminf(lo, areas[i]); hi = fmaxf(hi, areas[i]); }
    if (sum <= 0 || lo <= 0) return 1e30f;
    float s2 = side * side, sum2 = sum * sum;
    return fmaxf(s2 * hi / sum2, sum2 / (s2 * lo));
}

static void layout(ui_rect r) {
    float area = r.w * r.h;
    float areas[MAX_ITEMS];
    int n = 0;
    for (int i = 0; i < item_count; ++i) {
        areas[i] = total ? (float)((double)items[i].size / (double)total * area) : 0;
        if (areas[i] < 1) areas[i] = 0;
        if (areas[i] > 0) n = i + 1;
        items[i].rect = (ui_rect){ 0, 0, 0, 0 };
    }
    int start = 0;
    while (start < n) {
        float side = fminf(r.w, r.h);
        int end = start + 1;
        while (end < n && worst(areas + start, end + 1 - start, side) <= worst(areas + start, end - start, side)) end++;
        float row = 0;
        for (int i = start; i < end; ++i) row += areas[i];
        if (r.w >= r.h) {           /* a column along the left */
            float cw = row / r.h, y = r.y;
            for (int i = start; i < end; ++i) {
                float h = areas[i] / cw;
                items[i].rect = (ui_rect){ r.x, y, cw, h };
                y += h;
            }
            r.x += cw; r.w -= cw;
        } else {                    /* a row along the top */
            float rh = row / r.w, x = r.x;
            for (int i = start; i < end; ++i) {
                float w = areas[i] / rh;
                items[i].rect = (ui_rect){ x, r.y, w, rh };
                x += w;
            }
            r.y += rh; r.h -= rh;
        }
        start = end;
    }
}

/* Stable colour per name: folders in cool hues, files warmer and dimmer. */
static uint32_t tint(const item *it) {
    uint32_t h = 2166136261u;
    for (const char *p = it->name; *p; ++p) h = (h ^ (unsigned char)*p) * 16777619u;
    static const uint32_t folders[] = { 0xff2f6f9f, 0xff3d7f6f, 0xff5a5fa8, 0xff2f8a8a, 0xff4a6fb0, 0xff3f7a50 };
    static const uint32_t files[] = { 0xff8a5a3a, 0xff7a4f6a, 0xff6f6a3a, 0xff8a4a4a, 0xff5f5f6f };
    return it->dir ? folders[h % 6] : files[h % 5];
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    ui_fill(g, 0, 0, w, h, K.bg);

    /* Header: back, breadcrumb, totals, actions */
    ui_fill(g, 0, 0, w, HEAD_H, K.panel);
    ui_fill(g, 0, HEAD_H - 1, w, 1, K.border);
    if (kit_icon_button(a, g, 1, (ui_rect){ 12, 12, 32, 32 }, ICON_UP, strcmp(cwd, "/") != 0, 0)) go_up();
    if (kit_icon_button(a, g, 2, (ui_rect){ 48, 12, 32, 32 }, ICON_REFRESH, 1, 0)) scan();
    /* Breadcrumb: "/" then one button per folder on the way to cwd. */
    char labels[16][128], paths[16][256];
    int segs = 0;
    emuru_strlcpy(labels[0], "/", sizeof(labels[0]));
    emuru_strlcpy(paths[0], "/", sizeof(paths[0]));
    segs = 1;
    for (const char *p = cwd + 1; *p && segs < 16;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        snprintf(labels[segs], sizeof(labels[0]), "%.*s", (int)len, p);
        join(paths[segs], sizeof(paths[0]), paths[segs - 1], labels[segs]);
        segs++;
        p += len + (slash ? 1 : 0);
    }
    float bx = 92;
    for (int i = 0; i < segs; ++i) {
        float lw = ui_text_width(K.bold, labels[i]) + 16;
        if (bx + lw > w - 180) break;
        ui_rect r = { bx, 12, lw, 32 };
        int here = i == segs - 1, over = ui_inside(a, r);
        if (over && !here) ui_round(g, r.x, r.y, r.w, r.h, 6, K.hover);
        ui_text_box(g, K.bold, r, 1, here ? K.text : K.dim, labels[i]);
        if (over && !here && a->mouse_pressed) { go(paths[i]); return; }
        bx += lw;
        if (i > 0 && !here) { ui_text_box(g, K.body, (ui_rect){ bx - 4, 12, 8, 32 }, 1, K.faint, "/"); bx += 4; }
    }
    char size_text[32], line[160];
    kit_human_size(total, size_text, sizeof(size_text));
    snprintf(line, sizeof(line), "%s in %d files  \xc2\xb7  measured in %llu ms", size_text, total_files,
             (unsigned long long)(scanned_at_us / 1000));
    ui_text_box(g, K.small, (ui_rect){ 16, 52, w - 32, 32 }, 0, K.dim, status[0] ? status : line);
    if (kit_button_ex(a, g, 3, (ui_rect){ w - 160, 12, 148, 32 }, "Open in Files", ICON_FOLDER, KIT_BUTTON, 1, 0)) {
        static desk_app apps[DESK_MAX_APPS];
        int n = desk_apps_load(apps, DESK_MAX_APPS);
        for (int i = 0; i < n; ++i)
            if (!strcmp(apps[i].command, "files")) {
                emuru_process p;
                if (desk_launch(&apps[i], cwd, &p) >= 0) emuru_object_close(p.output.token);
            }
    }

    /* The map */
    ui_rect map = { 8, HEAD_H + 8, w - 16, h - HEAD_H - 16 };
    layout(map);
    int hovered = -1;
    for (int i = 0; i < item_count; ++i) {
        ui_rect r = items[i].rect;
        if (r.w < 1 || r.h < 1) continue;
        ui_rect inner = { r.x + 1, r.y + 1, r.w - 2, r.h - 2 };
        int over = ui_inside(a, inner);
        if (over) hovered = i;
        uint32_t c = tint(&items[i]);
        if (over) c = kit_mix(c, 0xffffffff, 0.18f);
        ui_round(g, inner.x, inner.y, inner.w, inner.h, inner.w > 12 && inner.h > 12 ? 4 : 0, c);
        if (inner.w > 56 && inner.h > 34) {
            ui_clip_push(g, inner.x, inner.y, inner.w, inner.h);
            if (items[i].dir) ui_icon(g, K.icons, ICON_FOLDER, (ui_rect){ inner.x + 4, inner.y + 4, 22, 22 }, 0xd0ffffff);
            float tx = inner.x + (items[i].dir ? 28 : 8);
            kit_label(g, K.bold, (ui_rect){ tx, inner.y + 4, inner.w - (tx - inner.x) - 6, 22 }, 0, 0xffffffff, items[i].name);
            char sz[32];
            kit_human_size(items[i].size, sz, sizeof(sz));
            if (inner.h > 48) ui_text_box(g, K.small, (ui_rect){ inner.x + 8, inner.y + 26, inner.w - 14, 18 }, 0, 0xc8ffffff, sz);
            ui_clip_pop(g);
        }
        if (over && a->mouse_pressed && items[i].dir) {
            char next[256];
            join(next, sizeof(next), cwd, items[i].name);
            go(next);
            return;
        }
    }
    if (!item_count) ui_text_box(g, K.title, map, 1, K.faint, "Empty folder");

    /* Hover card */
    if (hovered >= 0) {
        item *it = &items[hovered];
        char path[256], sz[32], card[320];
        join(path, sizeof(path), cwd, it->name);
        kit_human_size(it->size, sz, sizeof(sz));
        double share = total ? 100.0 * (double)it->size / (double)total : 0;
        if (it->dir) snprintf(card, sizeof(card), "%s  \xc2\xb7  %s  \xc2\xb7  %.1f%%  \xc2\xb7  %d files", path, sz, share, it->files);
        else snprintf(card, sizeof(card), "%s  \xc2\xb7  %s  \xc2\xb7  %.1f%%", path, sz, share);
        float cw = kit_minf(ui_text_width(K.small, card) + 24, w - 24);
        float cx = kit_clampf((float)a->mouse_x + 14, 12, w - cw - 12);
        float cy = kit_clampf((float)a->mouse_y + 18, HEAD_H + 8, h - 40);
        ui_shadow(g, cx, cy + 4, cw, 30, 8, 16, 0x50000000);
        ui_round(g, cx, cy, cw, 30, 8, K.surface);
        ui_border(g, cx, cy, cw, 30, 1, K.border);
        kit_label(g, K.small, (ui_rect){ cx + 12, cy, cw - 24, 30 }, 0, K.text, card);
        a->dirty = 1;
    }
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    if (e->code == EMURU_KEY_BACKSPACE || (e->code == EMURU_KEY_UP && (e->modifiers & EMURU_MOD_ALT))) go_up();
    else if (emuru_key_text(e->code, 0) == 'r' || e->code == 63 /* F5 */) scan();
}

int main(int argc, char **argv) {
    if (ui_app_init(&app, "Space", 1100, 720, 480, 360, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    if (argc > 1 && argv[1][0] == '/') emuru_strlcpy(cwd, argv[1], sizeof(cwd));
    scan();
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
