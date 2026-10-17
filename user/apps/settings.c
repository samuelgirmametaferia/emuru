/* Settings — the one place to change Emuru.
 *
 *   System             display, memory, processors
 *   Personalization    rice, wallpaper gallery, widgets, cursor, workspaces
 *   Input              tap to click, double-click speed (with a test area)
 *   Users & Security   your session, elevation, users, guards, audit (ark)
 *   Storage            volume, fsck, defragmentation
 *   Apps               every app as it declares itself
 *   About
 *
 * Desktop preferences live in desk_settings (shared by every rice and app);
 * authority goes through the ark broker, which decides and explains. The page
 * list is a sidebar on wide windows and a tab strip on narrow ones.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>
#include "kit.h"
#include "../ui/desk.h"

#define SIDE_W 208
#define SCROLL_W 12
#define PAGES 7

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

static const char *page_names[PAGES] = { "System", "Personalization", "Input", "Users & Security", "Storage", "Apps", "About" };
static const uint32_t page_icons[PAGES] = { ICON_DESKTOP, ICON_PALETTE, ICON_GAMES, ICON_LOCK, ICON_STORAGE, ICON_APPS, ICON_INFO };
enum { P_SYSTEM, P_PERSONAL, P_INPUT, P_SECURITY, P_STORAGE, P_APPS, P_ABOUT };

static desk_settings prefs;
static int prefs_loaded;
static desk_app registry[DESK_MAX_APPS];
static int registry_count = -1;

/* Broker conversation shown under the action that produced it. */
static char notice[600];
static int notice_ok;
static void set_notice(long r, const char *reply) {
    snprintf(notice, sizeof(notice), "%s", reply[0] ? reply : (r < 0 ? "denied" : "done"));
    size_t n = strlen(notice);
    while (n && notice[n - 1] == '\n') notice[--n] = 0;
    notice_ok = r >= 0;
}

static void save_prefs(void) { desk_settings_save(&prefs); }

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

/* ---- personalization: wallpapers, widgets, cursor, workspaces ------------ */
typedef struct { char name[32]; rl_image_info thumb; int loaded; } wall;
static wall walls[16];
static int wall_count = -1;

static int load_eimg(const char *path, rl_image_info *out) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return -1;
    char head[12];
    uint32_t w, h;
    if (emuru_file_read(f, 0, head, 12) != 12 || memcmp(head, "EIMG", 4)) { emuru_object_close(f.token); return -1; }
    memcpy(&w, head + 4, 4);
    memcpy(&h, head + 8, 4);
    if (w > 512 || h > 512 || rl_image_create(w, h, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, out)) {
        emuru_object_close(f.token);
        return -1;
    }
    emuru_file_read(f, 12, out->pixels, (size_t)w * h * 4);
    emuru_object_close(f.token);
    rl_upload(out->handle, 0, 0, 0, 0);
    return 0;
}

static void scan_walls(void) {
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/assets", entries, 64);
    wall_count = 0;
    for (long i = 0; i < n && wall_count < 16; ++i) {
        size_t len = strlen(entries[i].name);
        if (strncmp(entries[i].name, "wall-", 5) || len < 10) continue;
        wall *w = &walls[wall_count++];
        memset(w, 0, sizeof(*w));
        snprintf(w->name, sizeof(w->name), "%.*s", (int)(len - 9), entries[i].name + 5);
        char path[96];
        snprintf(path, sizeof(path), "/system/assets/thumb-%s.img", w->name);
        w->loaded = load_eimg(path, &w->thumb) == 0;
    }
}

static int toggle_row(ui_app *a, ui_gfx *g, cursor *c, uintptr_t id, const char *label, const char *hint, int *on) {
    kit_label(g, K.body, (ui_rect){ c->x, c->y, c->w - 60, 22 }, 0, K.text, label);
    if (hint) kit_label(g, K.small, (ui_rect){ c->x, c->y + 22, c->w - 60, 20 }, 0, K.dim, hint);
    int changed = kit_toggle(a, g, id, c->x + c->w - 44, c->y + 8, on);
    c->y += hint ? 52 : 36;
    return changed;
}

static void page_personal_extra(ui_app *a, ui_gfx *g, cursor *c) {
    if (wall_count < 0) scan_walls();
    heading(g, c, "Wallpaper");
    float tw = 176, th = 99, gap = 12;
    int cols = (int)((c->w + gap) / (tw + gap));
    if (cols < 1) cols = 1;
    for (int i = -3; i < wall_count; ++i) {
        int k = i + 3;
        ui_rect r = { c->x + (k % cols) * (tw + gap), c->y + (k / cols) * (th + 34), tw, th };
        char path[96] = "";
        if (i >= 0) snprintf(path, sizeof(path), "/system/assets/wall-%s.img", walls[i].name);
        if (i == -1) snprintf(path, sizeof(path), "%s", DESK_LIVE_GALAXY);
        if (i == -2) snprintf(path, sizeof(path), "%s", DESK_LIVE_AURORA);
        int chosen = i == -3 ? !prefs.wallpaper[0] : !strcmp(prefs.wallpaper, path);
        int over = ui_inside(a, r);
        if (i >= 0 && walls[i].loaded)
            ui_image(g, walls[i].thumb.handle, (float)walls[i].thumb.width, (float)walls[i].thumb.height,
                     (ui_rect){ 0, 0, (float)walls[i].thumb.width, (float)walls[i].thumb.height }, r, 0xffffffff);
        else if (i == -1) {
            /* Live: a small static impression of the galaxy. */
            ui_gradient(g, r.x, r.y, r.w, r.h, 0xff07081a, 0xff020205);
            ui_shadow(g, r.x + r.w * 0.30f, r.y + r.h * 0.28f, r.w * 0.40f, r.h * 0.44f, r.h * 0.22f, r.h * 0.20f, 0x90ffcf8a);
            ui_shadow(g, r.x + r.w * 0.16f, r.y + r.h * 0.18f, r.w * 0.68f, r.h * 0.64f, r.h * 0.32f, r.h * 0.26f, 0x507aa0ff);
            ui_icon(g, K.icons, ICON_PLAY, (ui_rect){ r.x + r.w - 30, r.y + 4, 26, 26 }, 0xccffffff);
        } else if (i == -2) {
            /* Live: a still of the aurora's curtains over a night sky. */
            ui_gradient(g, r.x, r.y, r.w, r.h, 0xff030614, 0xff0b1a24);
            ui_shadow(g, r.x + r.w * 0.05f, r.y + r.h * 0.38f, r.w * 0.9f, r.h * 0.16f, r.h * 0.08f, r.h * 0.16f, 0xa035f08c);
            ui_shadow(g, r.x + r.w * 0.20f, r.y + r.h * 0.22f, r.w * 0.6f, r.h * 0.12f, r.h * 0.06f, r.h * 0.14f, 0x709a50f0);
            ui_icon(g, K.icons, ICON_PLAY, (ui_rect){ r.x + r.w - 30, r.y + 4, 26, 26 }, 0xccffffff);
        } else {
            kit_box(g, r, K.surface);
            ui_icon(g, K.icons_big, ICON_DESKTOP, r, K.dim);
        }
        ui_border(g, r.x - (chosen ? 3 : 1), r.y - (chosen ? 3 : 1), r.w + (chosen ? 6 : 2), r.h + (chosen ? 6 : 2),
                  chosen ? 3 : 1, chosen ? K.accent : over ? K.dim : K.border);
        char label[40];
        snprintf(label, sizeof(label), "%s", i == -3 ? "Rice default" : i == -2 ? "Aurora (live)" : i == -1 ? "Galaxy (live)" : walls[i].name);
        if (label[0] >= 'a' && label[0] <= 'z') label[0] = (char)(label[0] - 32);
        ui_text_box(g, K.small, (ui_rect){ r.x, r.y + r.h + 4, r.w, 22 }, 1, chosen ? K.text : K.dim, label);
        if (over && a->mouse_pressed) {
            snprintf(prefs.wallpaper, sizeof(prefs.wallpaper), "%s", path);
            save_prefs();
        }
    }
    c->y += ((wall_count + 2 + cols) / cols) * (th + 34) + 8;

    heading(g, c, "Widgets");
    static const struct { const char *label, *hint; unsigned bit; } widgets[] = {
        { "Clock and date", "On empty workspaces", DESK_W_CLOCK },
        { "System readout", "CPU, memory, renderer, uptime", DESK_W_STATS },
        { "Shortcut legend", "The keys that matter in this rice", DESK_W_KEYS },
        { "Rice artwork", "Lupine's running wolf", DESK_W_HERO },
        { "Counters in the top bar", "Live CPU, memory and process counts", DESK_W_BAR_STATS },
    };
    for (int i = 0; i < 5; ++i) {
        int on = (prefs.widgets & widgets[i].bit) != 0;
        if (toggle_row(a, g, c, 400 + (uintptr_t)i, widgets[i].label, widgets[i].hint, &on)) {
            if (on) prefs.widgets |= widgets[i].bit; else prefs.widgets &= ~widgets[i].bit;
            save_prefs();
        }
    }
    heading(g, c, "Pointer and workspaces");
    int dark = prefs.cursor_dark;
    if (toggle_row(a, g, c, 420, "Dark cursor", "Black arrow with a light outline", &dark)) { prefs.cursor_dark = dark; save_prefs(); }
    int dynamic = prefs.workspaces == 0;
    if (toggle_row(a, g, c, 421, "Dynamic workspaces", "Grow as you use them (up to 9)", &dynamic)) {
        prefs.workspaces = dynamic ? 0 : 4;
        save_prefs();
    }
    if (!dynamic) {
        float v = (prefs.workspaces - 1) / 8.0f;
        char label[32];
        snprintf(label, sizeof(label), "%d workspaces", prefs.workspaces);
        kit_label(g, K.body, (ui_rect){ c->x, c->y, 160, 24 }, 0, K.text, label);
        if (kit_slider(a, g, 422, (ui_rect){ c->x + 170, c->y, c->w - 190, 24 }, &v)) {
            prefs.workspaces = 1 + (int)(v * 8 + 0.5f);
            save_prefs();
        }
        c->y += 36;
    }
}

/* ---- input ------------------------------------------------------------------ */
static void page_input(ui_app *a, ui_gfx *g, cursor *c) {
    heading(g, c, "Pointer");
    int tap = prefs.tap_to_click;
    if (toggle_row(a, g, c, 500, "Single click opens", "Tap or click once to open files, icons and dock items (touchpads)", &tap)) {
        prefs.tap_to_click = tap;
        save_prefs();
    }
    float v = (prefs.double_click_ms - 150) / 750.0f;
    char label[48];
    snprintf(label, sizeof(label), "Double-click speed: %d ms", prefs.double_click_ms);
    kit_label(g, K.body, (ui_rect){ c->x, c->y, c->w, 24 }, 0, K.text, label);
    c->y += 28;
    if (kit_slider(a, g, 501, (ui_rect){ c->x + 8, c->y, c->w - 16, 24 }, &v)) {
        prefs.double_click_ms = 150 + (int)(v * 750);
        save_prefs();
        a->double_click_us = (uint64_t)prefs.double_click_ms * 1000;
    }
    c->y += 36;
    static int hits;
    static uint64_t flash;
    ui_rect test = { c->x, c->y, c->w, 72 };
    if (ui_inside(a, test) && a->double_click) { hits++; flash = emuru_time_us(); }
    int lit = emuru_time_us() - flash < 600000;
    kit_box(g, test, lit ? K.sel : K.surface);
    ui_border(g, test.x, test.y, test.w, test.h, 1, lit ? K.accent : K.border);
    char t[64];
    snprintf(t, sizeof(t), hits ? "Double-click here to test  \xc2\xb7  %d detected" : "Double-click here to test", hits);
    ui_text_box(g, K.body, test, 1, lit ? K.text : K.dim, t);
    c->y += 88;
}

/* ---- users & security (ark) ------------------------------------------------- */
static char whoami_text[512];
static uint64_t whoami_at;
static char pw[64], new_name[32], new_pw[64];
static char users_text[1024], guards_text[2048], audit_text[4096];

static const char *kv(const char *text, const char *key, char *out, size_t n) {
    size_t k = strlen(key);
    out[0] = 0;
    for (const char *p = text; *p;) {
        if (!strncmp(p, key, k) && p[k] == '=') {
            size_t len = strcspn(p + k + 1, "\n");
            if (len >= n) len = n - 1;
            memcpy(out, p + k + 1, len);
            out[len] = 0;
            break;
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return out;
}

static void refresh_security(void) {
    whoami_at = emuru_time_us();
    if (!emuru_env()->ark) return;
    emuru_ark_simple(ARK_WHOAMI, 0, 0, 0, whoami_text, sizeof(whoami_text));
    emuru_ark_simple(ARK_USER_LIST, 0, 0, 0, users_text, sizeof(users_text));
    emuru_ark_simple(ARK_GUARD_LIST, 0, 0, 0, guards_text, sizeof(guards_text));
    if (emuru_ark_simple(ARK_AUDIT, 12, 0, 0, audit_text, sizeof(audit_text)) < 0) audit_text[0] = 0;
}

static void text_block(ui_gfx *g, cursor *c, const char *text, ui_font *font, uint32_t color) {
    for (const char *p = text; *p;) {
        size_t len = strcspn(p, "\n");
        char line[200];
        snprintf(line, sizeof(line), "%.*s", (int)(len < 199 ? len : 199), p);
        for (char *q = line; *q; ++q) if (*q == '\t') *q = ' ';
        kit_label(g, font, (ui_rect){ c->x, c->y, c->w, 22 }, 0, color, line);
        c->y += 22;
        p += len;
        if (*p) ++p;
    }
}

static void page_security(ui_app *a, ui_gfx *g, cursor *c) {
    if (!emuru_env()->ark) {
        ui_text_box(g, K.body, (ui_rect){ c->x, c->y, c->w, 32 }, 0, K.dim, "Settings was started without the ark capability.");
        c->y += 40;
        return;
    }
    if (emuru_time_us() - whoami_at > 1000000) refresh_security();
    char session[48], owner[8], elevated[8], left[16], machine_owner[48];
    kv(whoami_text, "session", session, sizeof(session));
    kv(whoami_text, "owner", owner, sizeof(owner));
    kv(whoami_text, "elevated", elevated, sizeof(elevated));
    kv(whoami_text, "lease_seconds", left, sizeof(left));
    kv(whoami_text, "machine_owner", machine_owner, sizeof(machine_owner));
    heading(g, c, "You");
    row(g, c, "Session", session);
    row(g, c, "Machine owner", machine_owner);
    char status[64];
    snprintf(status, sizeof(status), elevated[0] == '1' ? "elevated, %s s left" : "not elevated", left);
    row(g, c, "Admin rules", status);
    ui_text_box(g, K.small, (ui_rect){ c->x, c->y, c->w, 20 }, 0, K.dim,
                "Ark has no root: even the owner proves it is them before admin rules (owner!) accept a request.");
    c->y += 30;
    float bw = 120;
    if (!strncmp(machine_owner, "(none", 5)) {
        /* First boot: claim the machine from the GUI (ark setup). */
        heading(g, c, "Set up this machine");
        float fw = (c->w - bw - 24) / 2;
        kit_field(a, g, 620, (ui_rect){ c->x, c->y, fw, 36 }, new_name, sizeof(new_name), "your name (a-z)", 0);
        kit_field_ex(a, g, 621, (ui_rect){ c->x + fw + 12, c->y, fw, 36 }, new_pw, sizeof(new_pw), "choose a password", 0, 1);
        if (kit_button(a, g, 622, (ui_rect){ c->x + c->w - bw, c->y, bw, 36 }, "Own it", KIT_PRIMARY)) {
            char reply[256];
            long r = emuru_ark_call(ARK_SETUP, 0, new_name, new_pw, strlen(new_pw), 0, reply, sizeof(reply));
            memset(new_pw, 0, sizeof(new_pw));
            if (r == 0) {
                snprintf(reply, sizeof(reply), "%s owns this machine. Restart (power menu) to sign the desktop in as %s.",
                         new_name, new_name);
                new_name[0] = 0;
            }
            set_notice(r, reply);
            refresh_security();
        }
        c->y += 48;
        if (notice[0]) {
            kit_label(g, K.small, (ui_rect){ c->x, c->y, c->w, 22 }, 0, notice_ok ? K.ok : K.danger, notice);
            c->y += 30;
        }
        return;
    }
    if (elevated[0] != '1') {
        int enter = kit_field_ex(a, g, 600, (ui_rect){ c->x, c->y, c->w - bw - 12, 36 }, pw, sizeof(pw), "password", 0, 1) == 1;
        if (kit_button(a, g, 601, (ui_rect){ c->x + c->w - bw, c->y, bw, 36 }, "Elevate", KIT_PRIMARY) || enter) {
            char reply[256];
            long r = emuru_ark_call(ARK_ELEVATE, 0, 0, pw, strlen(pw), 0, reply, sizeof(reply));
            memset(pw, 0, sizeof(pw));
            set_notice(r, reply);
            refresh_security();
        }
    } else if (kit_button(a, g, 602, (ui_rect){ c->x, c->y, bw, 36 }, "Drop", KIT_BUTTON)) {
        char reply[128];
        set_notice(emuru_ark_simple(ARK_DROP, 0, 0, 0, reply, sizeof(reply)), reply);
        refresh_security();
    }
    c->y += 48;
    if (notice[0]) {
        kit_label(g, K.small, (ui_rect){ c->x, c->y, c->w, 22 }, 0, notice_ok ? K.ok : K.danger, notice);
        c->y += 30;
    }
    heading(g, c, "Users");
    text_block(g, c, users_text, K.body, K.text);
    c->y += 8;
    float fw = (c->w - bw - 24) / 2;
    kit_field(a, g, 610, (ui_rect){ c->x, c->y, fw, 36 }, new_name, sizeof(new_name), "new user name", 0);
    kit_field_ex(a, g, 611, (ui_rect){ c->x + fw + 12, c->y, fw, 36 }, new_pw, sizeof(new_pw), "their password", 0, 1);
    if (kit_button(a, g, 612, (ui_rect){ c->x + c->w - bw, c->y, bw, 36 }, "Add user", KIT_BUTTON)) {
        char reply[256];
        long r = emuru_ark_call(ARK_USER_ADD, 0, new_name, new_pw, strlen(new_pw), 0, reply, sizeof(reply));
        memset(new_pw, 0, sizeof(new_pw));
        if (r == 0) new_name[0] = 0;
        set_notice(r, reply);
        refresh_security();
    }
    c->y += 48;
    heading(g, c, "Guarded folders");
    if (!guards_text[0]) { kit_label(g, K.body, (ui_rect){ c->x, c->y, c->w, 24 }, 0, K.dim, "No guards. Lock a folder from Files or with 'ark lock PATH'."); c->y += 32; }
    int gi = 0;
    for (const char *p = guards_text; *p && gi < 24; ++gi) {
        size_t len = strcspn(p, "\n");
        char line[256], path[160];
        snprintf(line, sizeof(line), "%.*s", (int)(len < 255 ? len : 255), p);
        snprintf(path, sizeof(path), "%.*s", (int)strcspn(line, "\t"), line);
        const char *members = strstr(line, "members=");
        char who[96];
        snprintf(who, sizeof(who), "%.*s", members ? (int)strcspn(members + 8, "\t") : 0, members ? members + 8 : "");
        kit_label(g, K.body, (ui_rect){ c->x, c->y, c->w * 0.5f, 32 }, 0, K.text, path);
        kit_label(g, K.small, (ui_rect){ c->x + c->w * 0.5f, c->y, c->w * 0.5f - bw - 8, 32 }, 0, K.dim, who);
        if (kit_button(a, g, 700 + (uintptr_t)gi, (ui_rect){ c->x + c->w - bw, c->y + 2, bw, 28 }, "Unlock", KIT_BUTTON)) {
            char reply[256];
            set_notice(emuru_ark_simple(ARK_GUARD_CLEAR, 0, path, 0, reply, sizeof(reply)), reply);
            refresh_security();
        }
        c->y += 34;
        p += len;
        if (*p) ++p;
    }
    if (owner[0] == '1') {
        heading(g, c, "Recent audit");
        text_block(g, c, audit_text[0] ? audit_text : "(empty)", K.mono, K.dim);
    }
}

/* ---- storage ----------------------------------------------------------------- */
static char fs_text[1024], check_text[2048];
static uint64_t fs_at;
static void page_storage(ui_app *a, ui_gfx *g, cursor *c) {
    if (emuru_time_us() - fs_at > 2000000 && emuru_env()->ark) {
        fs_at = emuru_time_us();
        emuru_ark_simple(ARK_FS_STATS, 0, 0, 0, fs_text, sizeof(fs_text));
    }
    char v[8][24], line[96];
    const char *keys[] = { "block_size", "total_blocks", "free_blocks", "objects", "transaction", "journal_used", "journal_total", "fragmentation_bp" };
    for (int i = 0; i < 8; ++i) kv(fs_text, keys[i], v[i], sizeof(v[i]));
    unsigned long long bs = strtoull(v[0], 0, 10), total = strtoull(v[1], 0, 10) * bs, freeb = strtoull(v[2], 0, 10) * bs;
    heading(g, c, "Object filesystem");
    snprintf(line, sizeof(line), "%llu MB used of %llu MB", (total - freeb) >> 20, total >> 20);
    row(g, c, "Volume", line);
    meter(g, c, total ? (float)(total - freeb) / (float)total : 0);
    row(g, c, "Objects", v[3]);
    snprintf(line, sizeof(line), "%s of %s blocks, transaction %s", v[5], v[6], v[4]);
    row(g, c, "Journal", line);
    unsigned long bp = strtoul(v[7], 0, 10);
    snprintf(line, sizeof(line), "%lu.%02lu%% of free space", bp / 100, bp % 100);
    row(g, c, "Fragmentation", line);
    c->y += 12;
    float bw = 160;
    if (kit_button(a, g, 800, (ui_rect){ c->x, c->y, bw, 36 }, "Check now", KIT_BUTTON)) {
        long r = emuru_ark_simple(ARK_FS_CHECK, 0, 0, 0, check_text, sizeof(check_text));
        if (r < 0) set_notice(r, check_text), check_text[0] = 0; else notice[0] = 0;
    }
    if (kit_button(a, g, 801, (ui_rect){ c->x + bw + 12, c->y, bw, 36 }, "Defragment", KIT_BUTTON)) {
        char reply[512];
        long r = emuru_ark_simple(ARK_FS_DEFRAG, 0, 0, 0, reply, sizeof(reply));
        set_notice(r, reply);
        fs_at = 0;
    }
    c->y += 48;
    if (notice[0]) {
        kit_label(g, K.small, (ui_rect){ c->x, c->y, c->w, 22 }, 0, notice_ok ? K.ok : K.danger, notice);
        c->y += 30;
    }
    if (check_text[0]) {
        heading(g, c, "Last check");
        text_block(g, c, check_text, K.mono, K.text);
    }
    ui_text_box(g, K.small, (ui_rect){ c->x, c->y + 8, c->w, 22 }, 0, K.faint,
                "Checking reads and verifies every block. Defragmenting rewrites files and needs elevation.");
    c->y += 36;
}

static void page_apps(ui_app *a, ui_gfx *g, cursor *c, float view_top, float view_h) {
    heading(g, c, "Installed apps");
    if (registry_count < 0) registry_count = desk_apps_load(registry, DESK_MAX_APPS);
    if (registry_count <= 0) { ui_text_box(g, K.body, (ui_rect){ c->x, c->y, c->w, 32 }, 0, K.dim, "No app manifests in /system/apps."); c->y += 40; return; }
    for (int i = 0; i < registry_count; ++i) {
        desk_app *entry = &registry[i];
        ui_rect r = { c->x, c->y, c->w, 56 };
        int over = ui_inside(a, r) && a->mouse_y >= view_top && a->mouse_y < view_top + view_h;
        int sel = !strcmp(selected_app, entry->command);
        kit_row_bg(g, r, sel, over, i & 1);
        ui_round(g, r.x + 10, r.y + 10, 36, 36, 8, entry->color);
        ui_icon(g, K.icons, entry->icon, (ui_rect){ r.x + 10, r.y + 10, 36, 36 }, 0xffffffff);
        kit_label(g, K.bold, (ui_rect){ r.x + 60, r.y + 8, r.w - 180, 22 }, 0, K.text, entry->name);
        kit_label(g, K.small, (ui_rect){ r.x + 60, r.y + 30, r.w - 180, 20 }, 0, K.dim, entry->description);
        if (over && a->mouse_pressed) {
            emuru_strlcpy(selected_app, entry->command, sizeof(selected_app));
            if (a->double_click || a->single_click) {
                emuru_process p;
                if (desk_launch(entry, "", &p) >= 0) emuru_object_close(p.output.token);
            }
        }
        c->y += 56;
    }
    ui_text_box(g, K.small, (ui_rect){ c->x, c->y + 8, c->w, 24 }, 0, K.faint,
                "Apps declare their own name, icon and permissions in /system/apps/NAME.app.");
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
            if (over && a->mouse_pressed && page != i) { page = i; scroll_y = 0; notice[0] = 0; }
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
    if (!narrow || page != P_ABOUT) {
        ui_text_box(g, K.title, (ui_rect){ c.x, c.y, c.w, 40 }, 0, K.text, page_names[page]);
        c.y += 48;
    }
    if (!prefs_loaded) { desk_settings_load(&prefs, 0); prefs_loaded = 1; }
    switch (page) {
    case P_SYSTEM: page_system(g, &c, &si, &di); break;
    case P_PERSONAL: page_personalization(a, g, &c, view_top, view_h); page_personal_extra(a, g, &c); break;
    case P_INPUT: page_input(a, g, &c); break;
    case P_SECURITY: page_security(a, g, &c); break;
    case P_STORAGE: page_storage(a, g, &c); break;
    case P_APPS: page_apps(a, g, &c, view_top, view_h); break;
    default: page_about(g, &c, &si); break;
    }
    content_h = c.y - start_y + 48;
    ui_clip_pop(g);
    kit_scrollbar(a, g, 20, (ui_rect){ w - SCROLL_W, view_top, SCROLL_W, view_h }, &scroll_y, content_h, view_h);
    /* Live pages tick once a second; static pages repaint on input only. */
    a->redraw_interval_us = (page == P_SYSTEM || page == P_ABOUT || page == P_SECURITY || page == P_STORAGE ||
                             (page == P_PERSONAL && switching[0])) ? 1000000 : (a->keyboard_focus ? 530000 : 0);
}

int main(void) {
    if (ui_app_init(&app, "Settings", 960, 680, 320, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    app.draw = draw;
    ui_app_run(&app);
    return 0;
}
