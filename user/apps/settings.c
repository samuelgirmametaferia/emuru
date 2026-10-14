/* Settings — system information, desktop rice, installed apps and about.
 * The page list is a sidebar on wide windows and a tab strip on narrow ones;
 * page content scrolls. Only pages that show live data repaint on a timer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include "kit.h"

#define SIDE_W 208
#define SCROLL_W 12
#define PAGES 4

static ui_app app;
static int page;
static float scroll_y;
static float content_h;
static char current_rice[48];
static char switching[48];
static int rice_loaded;
static char selected_app[64];

typedef struct { char name[48], title[48], description[160]; } rice_info;
static rice_info rices[8];
static int rice_count;

static const char *page_names[PAGES] = { "System", "Personalization", "Apps", "About" };
static const uint32_t page_icons[PAGES] = { ICON_DESKTOP, ICON_PALETTE, ICON_APPS, ICON_INFO };

static void read_small(const char *path, char *out, size_t n) {
    out[0] = 0;
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return;
    long r = emuru_file_read(f, 0, out, n - 1);
    emuru_object_close(f.token);
    if (r < 0) r = 0;
    out[r] = 0;
}

static void load_rices(void) {
    rice_loaded = 1;
    static emuru_entry list[8];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/rices", list, 8);
    rice_count = 0;
    for (long i = 0; i < n && rice_count < 8; ++i) {
        rice_info *r = &rices[rice_count++];
        memset(r, 0, sizeof(*r));
        emuru_strlcpy(r->name, list[i].name, sizeof(r->name));
        emuru_strlcpy(r->title, list[i].name, sizeof(r->title));
        char path[128], ini[512];
        snprintf(path, sizeof(path), "/system/rices/%s/rice.ini", list[i].name);
        read_small(path, ini, sizeof(ini));
        for (char *line = strtok(ini, "\n"); line; line = strtok(0, "\n")) {
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            size_t len = strlen(eq + 1);
            while (len && (eq[len] == '\r' || eq[len] == ' ')) eq[len--] = 0;
            if (!strcmp(line, "title")) emuru_strlcpy(r->title, eq + 1, sizeof(r->title));
            else if (!strcmp(line, "description")) emuru_strlcpy(r->description, eq + 1, sizeof(r->description));
        }
    }
    if (!ui_rice_requested(current_rice, sizeof(current_rice))) {
        read_small("/system/rice/default", current_rice, sizeof(current_rice));
        for (char *p = current_rice; *p; ++p) if (*p == '\n' || *p == '\r' || *p == ' ') *p = 0;
    }
}

/* ---- layout helpers ------------------------------------------------------- */
typedef struct { float x, y, w; } cursor;

static void heading(ui_gfx *g, cursor *c, const char *s) {
    c->y += 8;
    ui_text_box(g, K.bold, (ui_rect){ c->x, c->y, c->w, 24 }, 0, K.text, s);
    ui_fill(g, c->x, c->y + 28, c->w, 1, K.border);
    c->y += 40;
}
static void row(ui_gfx *g, cursor *c, const char *k, const char *v) {
    float label_w = kit_minf(176, c->w * 0.4f);
    kit_label(g, K.body, (ui_rect){ c->x, c->y, label_w - 8, 32 }, 0, K.dim, k);
    kit_label(g, K.body, (ui_rect){ c->x + label_w, c->y, c->w - label_w, 32 }, 0, K.text, v);
    c->y += 32;
}
static void meter(ui_gfx *g, cursor *c, float frac) {
    frac = kit_clampf(frac, 0, 1);
    float label_w = kit_minf(176, c->w * 0.4f);
    ui_round(g, c->x + label_w, c->y + 4, c->w - label_w, 8, 4, K.border);
    ui_round(g, c->x + label_w, c->y + 4, (c->w - label_w) * frac, 8, 4, frac > 0.85f ? K.danger : K.accent);
    c->y += 20;
}

static void page_system(ui_gfx *g, cursor *c, const emuru_system_info *si, const rl_device_info *di) {
    char v[96];
    heading(g, c, "Display");
    snprintf(v, sizeof(v), "%u x %u", di->display_width, di->display_height);
    row(g, c, "Resolution", v);
    row(g, c, "Renderer", di->backend == RL_BACKEND_GPU ? "Rayleigh \xc2\xb7 host GPU (VirGL)" : "Rayleigh \xc2\xb7 software");
    snprintf(v, sizeof(v), "%u px", di->max_image_dimension);
    row(g, c, "Max texture size", v);
    heading(g, c, "Memory and processors");
    unsigned long used = (unsigned long)((si->memory_total - si->memory_free) >> 20), total = (unsigned long)(si->memory_total >> 20);
    snprintf(v, sizeof(v), "%lu MB of %lu MB used", used, total);
    row(g, c, "Memory", v);
    meter(g, c, total ? (float)used / (float)total : 0);
    snprintf(v, sizeof(v), "%u logical processor%s", si->cpus, si->cpus == 1 ? "" : "s");
    row(g, c, "Processors", v);
    snprintf(v, sizeof(v), "%u", si->processes);
    row(g, c, "Processes", v);
    unsigned long s = (unsigned long)(si->uptime_us / 1000000);
    snprintf(v, sizeof(v), "%lu:%02lu:%02lu", s / 3600, s / 60 % 60, s % 60);
    row(g, c, "Uptime", v);
}

static void page_personalization(ui_app *a, ui_gfx *g, cursor *c, float view_top, float view_h) {
    heading(g, c, "Desktop rice");
    ui_text_box(g, K.small, (ui_rect){ c->x, c->y - 4, c->w, 20 }, 0, K.dim,
                "A rice is a complete desktop: window manager, shell and theme.");
    c->y += 24;
    if (!rice_count) ui_text_box(g, K.body, (ui_rect){ c->x, c->y, c->w, 32 }, 0, K.dim, "No rices are installed.");
    for (int i = 0; i < rice_count; ++i) {
        ui_rect r = { c->x, c->y, c->w, 80 };
        int chosen = !strcmp(current_rice, rices[i].name);
        int pending = !strcmp(switching, rices[i].name);
        int over = ui_inside(a, r) && a->mouse_y >= view_top && a->mouse_y < view_top + view_h;
        uintptr_t id = 300 + (uintptr_t)i;
        if (over && a->mouse_pressed && !chosen) a->active = id;
        int clicked = a->active == id && a->mouse_released && over;
        kit_box(g, r, a->active == id && over ? K.press : over && !chosen ? K.hover : K.surface);
        ui_border(g, r.x, r.y, r.w, r.h, chosen ? 2 : 1, chosen ? K.accent : K.border);
        ui_icon(g, K.icons_big, ICON_DESKTOP, (ui_rect){ r.x + 12, r.y, 40, r.h }, chosen ? K.accent : K.dim);
        kit_label(g, K.bold, (ui_rect){ r.x + 64, r.y + 12, r.w - 64 - 112, 24 }, 0, K.text, rices[i].title);
        kit_label(g, K.small, (ui_rect){ r.x + 64, r.y + 40, r.w - 64 - 16, 32 }, 0, K.dim,
                  rices[i].description[0] ? rices[i].description : "No description");
        const char *badge = chosen ? "Active" : pending ? "Switching..." : over ? "Switch" : "";
        if (badge[0]) {
            float bw = ui_text_width(K.small, badge) + 16;
            ui_rect b = { r.x + r.w - bw - 12, r.y + 12, bw, 24 };
            if (chosen) { ui_round(g, b.x, b.y, b.w, b.h, K.radius, K.accent); ui_text_box(g, K.small, b, 1, K.accent_text, badge); }
            else ui_text_box(g, K.small, b, 1, K.accent, badge);
        }
        if (clicked) {
            if (ui_rice_request(rices[i].name) == 0) emuru_strlcpy(switching, rices[i].name, sizeof(switching));
        }
        c->y += 88;
    }
    if (switching[0] && strcmp(switching, current_rice))
        ui_text_box(g, K.small, (ui_rect){ c->x, c->y, c->w, 24 }, 0, K.dim, "The desktop restarts into the new rice in a moment.");
    c->y += 32;
}

static void page_apps(ui_app *a, ui_gfx *g, cursor *c, float view_top, float view_h) {
    heading(g, c, "Installed apps");
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/apps", entries, 64);
    if (n <= 0) { ui_text_box(g, K.body, (ui_rect){ c->x, c->y, c->w, 32 }, 0, K.dim, "No apps found in /system/apps."); c->y += 40; return; }
    float size_w = 88;
    for (long i = 0; i < n; ++i) {
        ui_rect r = { c->x, c->y, c->w, 40 };
        int over = ui_inside(a, r) && a->mouse_y >= view_top && a->mouse_y < view_top + view_h;
        int sel = !strcmp(selected_app, entries[i].name);
        if (over && a->mouse_pressed) {
            emuru_strlcpy(selected_app, entries[i].name, sizeof(selected_app));
            if (a->double_click) {
                char path[96];
                snprintf(path, sizeof(path), "/system/apps/%s", entries[i].name);
                emuru_process p;
                emuru_pipe none = { 0 };
                if (emuru_process_spawn(path, "", EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_GPU, none, &p) >= 0)
                    emuru_object_close(p.output.token);
            }
        }
        kit_row_bg(g, r, sel, over, i & 1);
        ui_icon(g, K.icons, ICON_APPS, (ui_rect){ r.x + 8, r.y, 24, r.h }, K.accent);
        kit_label(g, K.body, (ui_rect){ r.x + 44, r.y, r.w - 44 - size_w - 16, r.h }, 0, K.text, entries[i].name);
        char sz[24];
        kit_human_size(entries[i].size, sz, sizeof(sz));
        ui_text_box(g, K.small, (ui_rect){ r.x + r.w - size_w - 8, r.y, size_w, r.h }, 2, K.dim, sz);
        c->y += 40;
    }
    ui_text_box(g, K.small, (ui_rect){ c->x, c->y + 8, c->w, 24 }, 0, K.faint, "Double-click an app to launch it.");
    c->y += 40;
}

static void page_about(ui_gfx *g, cursor *c, const emuru_system_info *si) {
    ui_text_box(g, K.title, (ui_rect){ c->x, c->y, c->w, 40 }, 0, K.text, "Emuru");
    c->y += 48;
    heading(g, c, "System");
    row(g, c, "Edition", "Emuru 0.9 (object-capability)");
    row(g, c, "Architecture", "x86_64, SMP");
    row(g, c, "Graphics API", "Rayleigh (explicit, Vulkan-style)");
    row(g, c, "Filesystem", "ObjectFS v2 on NVMe");
    row(g, c, "C library", "libemuru (ISO C + object API)");
    char v[64];
    unsigned long s = (unsigned long)(si->uptime_us / 1000000);
    snprintf(v, sizeof(v), "%lu:%02lu:%02lu", s / 3600, s / 60 % 60, s % 60);
    row(g, c, "Uptime", v);
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    if (!rice_loaded) load_rices();
    int narrow = w < 560;
    ui_fill(g, 0, 0, w, h, K.bg);
    float cx0, cy0;                 /* content origin */
    if (!narrow) {
        ui_fill(g, 0, 0, SIDE_W, h, K.surface);
        ui_fill(g, SIDE_W - 1, 0, 1, h, K.border);
        ui_text_box(g, K.bold, (ui_rect){ KIT_PAD, 8, SIDE_W - 2 * KIT_PAD, 40 }, 0, K.text, "Settings");
        for (int i = 0; i < PAGES; ++i) {
            ui_rect r = { 0, 56 + i * 40.0f, SIDE_W - 1, 40 };
            int over = ui_inside(a, r);
            kit_row_bg(g, r, page == i, over, 0);
            ui_icon(g, K.icons, page_icons[i], (ui_rect){ 12, r.y, 24, r.h }, page == i ? K.accent : K.dim);
            ui_text_box(g, K.body, (ui_rect){ 48, r.y, SIDE_W - 56, r.h }, 0, K.text, page_names[i]);
            if (over && a->mouse_pressed && page != i) { page = i; scroll_y = 0; }
        }
        cx0 = SIDE_W + 32;
        cy0 = 0;
    } else {
        ui_fill(g, 0, 0, w, 48, K.surface);
        ui_fill(g, 0, 47, w, 1, K.border);
        float tw = w / PAGES;
        for (int i = 0; i < PAGES; ++i) {
            ui_rect r = { i * tw, 0, tw, 47 };
            int over = ui_inside(a, r);
            if (over && page != i) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
            ui_icon(g, K.icons, page_icons[i], (ui_rect){ r.x, r.y + 2, r.w, 26 }, page == i ? K.accent : K.dim);
            ui_text_box(g, K.small, (ui_rect){ r.x, r.y + 28, r.w, 18 }, 1, page == i ? K.text : K.dim,
                        (page == i || w >= 400) ? page_names[i] : "");
            if (page == i) ui_fill(g, r.x + 8, r.y + 45, r.w - 16, 2, K.accent);
            if (over && a->mouse_pressed && page != i) { page = i; scroll_y = 0; }
        }
        cx0 = KIT_PAD;
        cy0 = 48;
    }
    float view_top = cy0, view_h = h - cy0;
    float col_w = w - cx0 - (narrow ? KIT_PAD : 32) - SCROLL_W;
    if (col_w > 720) col_w = 720;
    if (col_w < 120) col_w = 120;
    emuru_system_info si;
    emuru_system_query(&si);
    rl_device_info di;
    rl_query(&di);
    if (a->wheel) scroll_y -= a->wheel * 48;
    scroll_y = kit_clampf(scroll_y, 0, kit_maxf(0, content_h - view_h));
    ui_clip_push(g, narrow ? 0 : SIDE_W, view_top, w - (narrow ? 0 : SIDE_W), view_h);
    cursor c = { cx0, view_top + 24 - scroll_y, col_w };
    float start_y = c.y;
    if (!narrow || page != 3) {
        ui_text_box(g, K.title, (ui_rect){ c.x, c.y, c.w, 40 }, 0, K.text, page_names[page]);
        c.y += 48;
    }
    switch (page) {
    case 0: page_system(g, &c, &si, &di); break;
    case 1: page_personalization(a, g, &c, view_top, view_h); break;
    case 2: page_apps(a, g, &c, view_top, view_h); break;
    default: page_about(g, &c, &si); break;
    }
    content_h = c.y - start_y + 48;
    ui_clip_pop(g);
    kit_scrollbar(a, g, 20, (ui_rect){ w - SCROLL_W, view_top, SCROLL_W, view_h }, &scroll_y, content_h, view_h);
    /* Live pages tick once a second; static pages repaint on input only. */
    a->redraw_interval_us = (page == 0 || page == 3 || (page == 1 && switching[0])) ? 1000000 : 0;
}

int main(void) {
    if (ui_app_init(&app, "Settings", 900, 600, 320, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    app.draw = draw;
    ui_app_run(&app);
    return 0;
}
