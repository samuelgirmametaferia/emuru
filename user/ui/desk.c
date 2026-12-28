/* desk — shared desktop behaviour for every rice. See desk.h. */
#include "desk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include <emuru/ark.h>
#include <emuru/window.h>

/* ---- small file helpers --------------------------------------------------- */
static char *read_text(const char *path, size_t *length) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return 0;
    size_t cap = 2048, n = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (n + 1024 + 1 > cap) { cap *= 2; buf = realloc(buf, cap); }
        long r = emuru_file_read(f, n, buf + n, 1024);
        if (r <= 0) break;
        n += (size_t)r;
        if (r < 1024) break;
    }
    emuru_object_close(f.token);
    buf[n] = 0;
    if (length) *length = n;
    return buf;
}

static int write_text(const char *path, const char *text) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path,
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0)
        return -1;
    long r = emuru_file_write(f, 0, text, strlen(text));
    emuru_object_close(f.token);
    return r < 0 ? -1 : 0;
}

/* Calls fn(key, value) for each "key=value" line; comments start with '#'. */
static void each_pair(char *text, void (*fn)(void *, const char *, const char *), void *user) {
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
        char *eq = strchr(line, '=');
        if (line[0] != '#' && eq) {
            *eq = 0;
            fn(user, line, eq + 1);
        }
        line = next;
    }
}

/* ---- icons ------------------------------------------------------------------ */
static const struct { const char *name; uint32_t code; } icon_names[] = {
    { "folder", ICON_FOLDER }, { "document", ICON_DOCUMENT }, { "terminal", ICON_TERMINAL },
    { "note", ICON_NOTE }, { "calculator", ICON_CALCULATOR }, { "cube", ICON_CUBE },
    { "view-3d", ICON_VIEW_3D }, { "play", ICON_PLAY_CIRCLE }, { "movie", ICON_MOVIE },
    { "settings", ICON_SETTINGS }, { "monitoring", ICON_MONITORING }, { "school", ICON_SCHOOL },
    { "search", ICON_SEARCH }, { "grid", ICON_GRID }, { "power", ICON_POWER }, { "person", ICON_PERSON },
    { "home", ICON_HOME }, { "image", ICON_IMAGE }, { "music", ICON_MUSIC }, { "desktop", ICON_DESKTOP },
    { "apps", ICON_APPS }, { "info", ICON_INFO }, { "memory", ICON_MEMORY }, { "speed", ICON_SPEED },
    { "lock", ICON_LOCK }, { "storage", ICON_STORAGE }, { "board", ICON_BOARD }, { "games", ICON_GAMES },
    { "palette", ICON_PALETTE }, { "brush", ICON_BRUSH }, { "photos", ICON_PHOTOS },
    { "videocam", ICON_VIDEOCAM }, { "orbit", ICON_LANGUAGE }, { "chat", ICON_CHAT }, { "clock", ICON_SCHEDULE }, { "calendar", ICON_CALENDAR },
};

int desk_notify_poll(desk_note *out, int idle, uint64_t now_us) {
    static uint64_t last;
    if (!idle || now_us - last < 400000) return 0;
    last = now_us;
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), DESK_NOTIFY_DIR, entries, 64);
    int oldest = -1;
    for (long i = 0; i < n; ++i) {
        if (entries[i].kind != EMURU_ENTRY_FILE) continue;
        if (!entries[i].size) {
            /* Created but not yet written (a note is one write, so it is
             * either empty or whole). Only a writer that died leaves one
             * empty for long; names start with the posting time. */
            unsigned long long posted = strtoull(entries[i].name, 0, 10);
            if (posted && now_us > posted + 10000000ull) {
                char stale[200];
                snprintf(stale, sizeof(stale), "%s/%s", DESK_NOTIFY_DIR, entries[i].name);
                emuru_namespace_delete(emuru_root_namespace(), stale);
            }
            continue;
        }
        if (oldest < 0 || strcmp(entries[i].name, entries[oldest].name) < 0) oldest = (int)i;
    }
    if (oldest < 0) return 0;
    char path[200];
    snprintf(path, sizeof(path), "%s/%s", DESK_NOTIFY_DIR, entries[oldest].name);
    char *text = read_text(path, 0);
    emuru_namespace_delete(emuru_root_namespace(), path);
    if (!text) return 0;
    memset(out, 0, sizeof(*out));
    char *fields[3] = { 0, 0, 0 };
    char *p = text;
    for (int k = 0; k < 3 && p; ++k) {
        fields[k] = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = 0; p = nl + 1; } else p = 0;
    }
    snprintf(out->title, sizeof(out->title), "%s", fields[0] ? fields[0] : "");
    snprintf(out->body, sizeof(out->body), "%s", fields[1] ? fields[1] : "");
    snprintf(out->app, sizeof(out->app), "%s", fields[2] ? fields[2] : "");
    free(text);
    printf("desk: notification from %s: %s - %s\n", out->app[0] ? out->app : "?", out->title, out->body);
    return out->title[0] || out->body[0];
}

static rl_image_info capture;

int desk_capture_requested(uint64_t now_us) {
    static uint64_t last;
    if (now_us - last < 300000) return 0;
    last = now_us;
    emuru_entry e;
    if (emuru_namespace_describe(emuru_root_namespace(), DESK_CAPTURE_REQUEST, &e) != EMURU_OK) return 0;
    emuru_namespace_delete(emuru_root_namespace(), DESK_CAPTURE_REQUEST);
    return 1;
}

rl_image desk_capture_target(uint32_t width, uint32_t height) {
    if (capture.handle && (capture.width != width || capture.height != height)) {
        rl_destroy(capture.handle);
        memset(&capture, 0, sizeof(capture));
    }
    if (!capture.handle &&
        rl_image_create(width, height, RL_FORMAT_BGRA8, RL_USAGE_RENDER | RL_USAGE_SAMPLED | RL_USAGE_CPU, &capture))
        memset(&capture, 0, sizeof(capture));
    return capture.handle;
}

int desk_capture_save(char *path, size_t size) {
    if (!capture.handle || rl_download(capture.handle, 0, 0, 0, 0)) return -1;
    time_t now = time(0);
    struct tm *tm = gmtime(&now);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", tm);
    char pictures[160];
    ui_home_path(pictures, sizeof(pictures), "Pictures");
    emuru_namespace_create_directory(emuru_root_namespace(), pictures);
    snprintf(path, size, "%s/screenshot-%s.ppm", pictures, stamp);
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0)
        return -1;
    char header[32];
    int n = snprintf(header, sizeof(header), "P6\n%u %u\n255\n", capture.width, capture.height);
    long w = emuru_file_write(f, 0, header, (size_t)n);
    /* BGRA rows to RGB, 32 rows per write. */
    size_t row_bytes = (size_t)capture.width * 3;
    unsigned char *rows = malloc(row_bytes * 32);
    uint64_t offset = (uint64_t)n;
    for (uint32_t y = 0; rows && w >= 0 && y < capture.height; y += 32) {
        uint32_t count = capture.height - y < 32 ? capture.height - y : 32;
        for (uint32_t r = 0; r < count; ++r) {
            const uint8_t *src = (const uint8_t *)capture.pixels + (size_t)(y + r) * capture.stride;
            unsigned char *dst = rows + r * row_bytes;
            for (uint32_t x = 0; x < capture.width; ++x) {
                dst[x * 3 + 0] = src[x * 4 + 2];
                dst[x * 3 + 1] = src[x * 4 + 1];
                dst[x * 3 + 2] = src[x * 4 + 0];
            }
        }
        w = emuru_file_write(f, offset, rows, row_bytes * count);
        offset += row_bytes * count;
    }
    free(rows);
    emuru_object_close(f.token);
    if (w < 0 || !rows) return -1;
    printf("desk: screenshot %s\n", path);
    emuru_file done;
    if (emuru_namespace_open(emuru_root_namespace(), DESK_CAPTURE_DONE,
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &done) >= 0) {
        emuru_file_write(done, 0, path, strlen(path));
        emuru_object_close(done.token);
    }
    return 0;
}

static int query_all;

int desk_query_edit(char *q, size_t cap, uint32_t code, uint32_t mods) {
    size_t len = strlen(q);
    if (mods & EMURU_MOD_CTRL) {
        uint32_t letter = emuru_key_text(code, 0);
        if (letter == 'a') { query_all = len > 0; return 1; }
        if (letter == 'c') { if (len) ui_clipboard_put(q, len); return 1; }
        if (letter == 'u') { q[0] = 0; query_all = 0; return 1; }
        if (letter == 'w' || code == EMURU_KEY_BACKSPACE) {
            if (query_all) len = 0;
            while (len && q[len - 1] == ' ') len--;
            while (len && q[len - 1] != ' ') len--;
            q[len] = 0;
            query_all = 0;
            return 1;
        }
        if (letter == 'v') {
            size_t n = 0;
            char *clip = ui_clipboard_get(&n);
            if (query_all) { len = 0; query_all = 0; }
            for (size_t i = 0; clip && i < n && len + 1 < cap; ++i)
                if (clip[i] >= 32 && clip[i] < 127) q[len++] = clip[i];
                else if (clip[i] == '\n' || clip[i] == '\t') { if (len && q[len - 1] != ' ') q[len++] = ' '; }
            q[len] = 0;
            free(clip);
            return 1;
        }
        return 0;
    }
    if (code == EMURU_KEY_BACKSPACE) {
        if (query_all) len = 0; else if (len) len--;
        q[len] = 0;
        query_all = 0;
        return 1;
    }
    uint32_t text = emuru_key_text(code, mods);
    if (text < 32 || text >= 127) return 0;
    if (query_all) { len = 0; query_all = 0; }
    if (len + 1 < cap) { q[len] = (char)text; q[len + 1] = 0; }
    return 1;
}

uint32_t desk_icon_named(const char *name) {
    for (size_t i = 0; i < sizeof(icon_names) / sizeof(icon_names[0]); ++i)
        if (!strcmp(icon_names[i].name, name)) return icon_names[i].code;
    return ICON_APPS;
}

/* ---- app registry ----------------------------------------------------------- */
static unsigned parse_grants(const char *list) {
    unsigned g = 0;
    char word[24];
    while (*list) {
        size_t n = strcspn(list, ", ");
        if (n && n < sizeof(word)) {
            memcpy(word, list, n);
            word[n] = 0;
            if (!strcmp(word, "files-read")) g |= EMURU_GRANT_FILES_READ;
            else if (!strcmp(word, "files-write")) g |= EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE;
            else if (!strcmp(word, "launcher")) g |= EMURU_GRANT_LAUNCHER;
            else if (!strcmp(word, "ark")) g |= EMURU_GRANT_ARK;
            else if (!strcmp(word, "trace")) g |= EMURU_GRANT_ARK | EMURU_GRANT_TRACE;
            else if (!strcmp(word, "input")) g |= EMURU_GRANT_INPUT;
            else if (!strcmp(word, "network")) g |= EMURU_GRANT_NETWORK;
            else if (!strcmp(word, "topics")) g |= EMURU_GRANT_TOPICS;
        }
        list += n;
        while (*list == ',' || *list == ' ') ++list;
    }
    return g;
}

static void app_pair(void *user, const char *key, const char *value) {
    desk_app *a = user;
    if (!strcmp(key, "name")) snprintf(a->name, sizeof(a->name), "%s", value);
    else if (!strcmp(key, "command")) snprintf(a->command, sizeof(a->command), "%s", value);
    else if (!strcmp(key, "exec")) snprintf(a->exec, sizeof(a->exec), "%s", value);
    else if (!strcmp(key, "description")) snprintf(a->description, sizeof(a->description), "%s", value);
    else if (!strcmp(key, "category")) snprintf(a->category, sizeof(a->category), "%s", value);
    else if (!strcmp(key, "keywords")) snprintf(a->keywords, sizeof(a->keywords), "%s", value);
    else if (!strcmp(key, "icon")) a->icon = desk_icon_named(value);
    else if (!strcmp(key, "color")) a->color = 0xff000000u | (uint32_t)strtoul(value, 0, 16);
    else if (!strcmp(key, "grants")) a->grants = parse_grants(value);
    else if (!strcmp(key, "opens")) snprintf(a->opens, sizeof(a->opens), "%s", value);
}

int desk_list_has(const char *list, const char *word) {
    size_t n = strlen(word);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ') e++;
        if ((size_t)(e - p) == n && !emuru_strncasecmp(p, word, n)) return 1;
        p = e;
    }
    return 0;
}

int desk_app_for(const char *path, const desk_app *apps, int count) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    int fallback = -1;
    for (int i = 0; i < count; ++i) {
        if (dot && dot != base && dot[1] && desk_list_has(apps[i].opens, dot + 1)) return i;
        if (fallback < 0 && desk_list_has(apps[i].opens, "*")) fallback = i;
    }
    return fallback;
}

long desk_open_file(const char *path, emuru_process *out) {
    static desk_app apps[DESK_MAX_APPS];
    int count = desk_apps_load(apps, DESK_MAX_APPS);
    int i = desk_app_for(path, apps, count);
    if (i < 0) return -1;
    /* One argument: quote it when the path has spaces. */
    char arg[300];
    if (strchr(path, ' ')) snprintf(arg, sizeof(arg), "'%s'", path);
    else snprintf(arg, sizeof(arg), "%s", path);
    return desk_launch(&apps[i], arg, out);
}

static int by_name(const void *pa, const void *pb) {
    return strcmp(((const desk_app *)pa)->name, ((const desk_app *)pb)->name);
}

int desk_apps_load(desk_app *out, int max) {
    static emuru_entry entries[96];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/apps", entries, 96);
    int count = 0;
    for (long i = 0; i < n && count < max; ++i) {
        size_t len = strlen(entries[i].name);
        if (len < 5 || strcmp(entries[i].name + len - 4, ".app")) continue;
        char path[160];
        snprintf(path, sizeof(path), "/system/apps/%s", entries[i].name);
        char *text = read_text(path, 0);
        if (!text) continue;
        desk_app *a = &out[count];
        memset(a, 0, sizeof(*a));
        a->icon = ICON_APPS;
        a->color = 0xff3a3f47;
        each_pair(text, app_pair, a);
        free(text);
        if (!a->exec[0]) snprintf(a->exec, sizeof(a->exec), "/system/apps/%.*s", (int)(len - 4), entries[i].name);
        if (!a->command[0]) snprintf(a->command, sizeof(a->command), "%.*s", (int)(len - 4), entries[i].name);
        if (!a->name[0]) snprintf(a->name, sizeof(a->name), "%s", a->command);
        count++;
    }
    qsort(out, (size_t)count, sizeof(desk_app), by_name);
    return count;
}

long desk_launch(const desk_app *app, const char *arguments, emuru_process *out) {
    const emuru_environment *env = emuru_env();
    /* A desktop delegates what the app declared, intersected with what the
     * desktop itself holds; a right can be handed down, never minted. */
    unsigned grants = app->grants | EMURU_GRANT_GPU | EMURU_GRANT_FILES_READ | EMURU_GRANT_INPUT;
    if (!env->ark) grants &= ~(unsigned)(EMURU_GRANT_ARK | EMURU_GRANT_TRACE);
    if (!env->input) grants &= ~(unsigned)EMURU_GRANT_INPUT;
    grants &= ~(unsigned)EMURU_GRANT_INPUT;   /* apps get input through their window */
    emuru_pipe none = { 0 };
    long r = emuru_process_spawn(app->exec, arguments ? arguments : "", grants, none, out);
    return r < 0 ? r : (long)out->pid;
}

/* ---- settings ------------------------------------------------------------------ */
static void settings_pair(void *user, const char *key, const char *value) {
    desk_settings *s = user;
    if (!strcmp(key, "wallpaper")) snprintf(s->wallpaper, sizeof(s->wallpaper), "%s", value);
    else if (!strcmp(key, "workspaces")) s->workspaces = !strcmp(value, "dynamic") ? 0 : atoi(value);
    else if (!strcmp(key, "cursor")) s->cursor_dark = !strcmp(value, "dark");
    else if (!strcmp(key, "tap_to_click")) s->tap_to_click = atoi(value) != 0;
    else if (!strcmp(key, "double_click_ms")) s->double_click_ms = atoi(value);
    else if (!strcmp(key, "widgets")) {
        static const struct { const char *name; unsigned bit; } names[] = {
            { "clock", DESK_W_CLOCK }, { "stats", DESK_W_STATS }, { "keys", DESK_W_KEYS },
            { "hero", DESK_W_HERO }, { "media", DESK_W_MEDIA }, { "bar-stats", DESK_W_BAR_STATS },
        };
        s->widgets = 0;
        for (const char *p = value; *p;) {
            size_t n = strcspn(p, ",");
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
                if (strlen(names[i].name) == n && !strncmp(p, names[i].name, n)) s->widgets |= names[i].bit;
            p += n;
            if (*p == ',') ++p;
        }
    }
}

static uint64_t fnv(const char *text) {
    uint64_t h = 1469598103934665603ull;
    for (; *text; ++text) h = (h ^ (unsigned char)*text) * 1099511628211ull;
    return h | 1;
}

static void settings_defaults(desk_settings *s, unsigned widgets_default) {
    memset(s, 0, sizeof(*s));
    if (!widgets_default) widgets_default = DESK_WIDGETS_DEFAULT;
    s->widgets = widgets_default;
    s->workspaces = 0;
    s->tap_to_click = 1;
    s->double_click_ms = 450;
}

void desk_settings_load(desk_settings *s, unsigned widgets_default) {
    settings_defaults(s, widgets_default);
    char *text = read_text(DESK_SETTINGS_PATH, 0);
    if (!text) return;
    s->stamp = fnv(text);
    int has_widgets = strstr(text, "widgets=") != 0;
    each_pair(text, settings_pair, s);
    if (!has_widgets) s->widgets = widgets_default ? widgets_default : DESK_WIDGETS_DEFAULT;
    if (s->double_click_ms < 150 || s->double_click_ms > 900) s->double_click_ms = 450;
    if (s->workspaces < 0 || s->workspaces > 9) s->workspaces = 0;
    free(text);
}

int desk_settings_save(const desk_settings *s) {
    static const char *names[] = { "clock", "stats", "keys", "hero", "media", "bar-stats" };
    char widgets[96] = "";
    for (int i = 0; i < 6; ++i)
        if (s->widgets & (1u << i)) {
            if (widgets[0]) strcat(widgets, ",");
            strcat(widgets, names[i]);
        }
    char text[512];
    char ws[12];
    if (s->workspaces) snprintf(ws, sizeof(ws), "%d", s->workspaces); else snprintf(ws, sizeof(ws), "dynamic");
    snprintf(text, sizeof(text),
             "# Desktop settings shared by every rice (desk.h). Edit freely.\n"
             "wallpaper=%s\nwidgets=%s\nworkspaces=%s\ncursor=%s\ntap_to_click=%d\ndouble_click_ms=%d\n",
             s->wallpaper, widgets, ws, s->cursor_dark ? "dark" : "light", s->tap_to_click, s->double_click_ms);
    emuru_namespace_create_directory(emuru_root_namespace(), "/home/system/.config");
    return write_text(DESK_SETTINGS_PATH, text);
}

int desk_settings_poll(desk_settings *s, unsigned widgets_default, uint64_t now_us) {
    static uint64_t last;
    if (now_us - last < 1500000) return 0;
    last = now_us;
    desk_settings fresh;
    desk_settings_load(&fresh, widgets_default);
    if (fresh.stamp == s->stamp) return 0;
    *s = fresh;
    return 1;
}

const char *desk_cursor_path(const desk_settings *s) {
    return s->cursor_dark ? "/system/assets/cursors-dark.img" : "/system/assets/cursors.img";
}

/* ---- taps ------------------------------------------------------------------------- */
int desk_tap(desk_tapper *t, int target, int x, int y, uint64_t now_us, int double_click_ms) {
    int dx = x - t->x, dy = y - t->y;
    int repeat = t->at_us && target == t->target && now_us - t->at_us < (uint64_t)double_click_ms * 1000 &&
                 dx * dx + dy * dy <= 100;
    t->target = target;
    t->x = x;
    t->y = y;
    t->at_us = repeat ? 0 : now_us;
    return !repeat;
}

/* ---- power and session ---------------------------------------------------------- */
const char *desk_user(void) {
    const char *user = getenv("USER");
    return user && *user ? user : "system";
}

int desk_power(int action, char *why, size_t size) {
    char reply[256] = "";
    long r = emuru_ark_simple(ARK_POWER, (uint64_t)action, 0, 0, reply, sizeof(reply));
    if (why && size) snprintf(why, size, "%s", reply[0] ? reply : "the broker refused");
    return r < 0 ? (int)r : 0;
}

int desk_unlock(const char *password, char *why, size_t size) {
    char reply[256] = "";
    const char *user = desk_user();
    if (!strcmp(user, "system")) return 0;          /* no owner yet: nothing to check against */
    long r = emuru_ark_call(ARK_LOGIN, 0, user, password, strlen(password), 0, reply, sizeof(reply));
    if (why && size) snprintf(why, size, "%s", r < 0 ? (reply[0] ? reply : "wrong password") : "");
    return r < 0 ? (int)r : 0;
}

/* ---- menus -------------------------------------------------------------------- */
void desk_menu_clear(desk_menu *m) {
    memset(m, 0, sizeof(*m));
    m->hover = -1;
}

desk_item *desk_menu_add(desk_menu *m, int id, const char *label, uint32_t icon, const char *hint) {
    if (m->count >= DESK_MENU_ITEMS) return 0;
    desk_item *it = &m->items[m->count++];
    memset(it, 0, sizeof(*it));
    it->id = id;
    it->icon = icon;
    it->enabled = 1;
    snprintf(it->label, sizeof(it->label), "%s", label);
    if (hint) snprintf(it->hint, sizeof(it->hint), "%s", hint);
    return it;
}

void desk_menu_show(desk_menu *m, float x, float y, float screen_w, float screen_h, const desk_style *st) {
    float w = 200;
    for (int i = 0; i < m->count; ++i) {
        float lw = ui_text_width(st->font, m->items[i].label) + (m->items[i].hint[0] ? ui_text_width(st->small, m->items[i].hint) + 24 : 0);
        if (lw + 64 > w) w = lw + 64;
    }
    if (m->title[0] && ui_text_width(st->small, m->title) + 32 > w) w = ui_text_width(st->small, m->title) + 32;
    float h = 2 * st->pad + (m->title[0] ? st->row_h : 0);
    for (int i = 0; i < m->count; ++i) h += st->row_h + (m->items[i].separator && i ? 9 : 0);
    if (x + w > screen_w - 4) x = screen_w - 4 - w;
    if (y + h > screen_h - 4) y = y - h > 4 ? y - h : screen_h - 4 - h;
    if (x < 4) x = 4;
    m->x = x; m->y = y; m->w = w; m->h = h;
    m->open = 1;
    m->hover = -1;
}

static int item_at(const desk_menu *m, const desk_style *st, int mx, int my) {
    if (!m->open || mx < m->x || mx >= m->x + m->w || my < m->y || my >= m->y + m->h) return -1;
    float y = m->y + st->pad + (m->title[0] ? st->row_h : 0);
    for (int i = 0; i < m->count; ++i) {
        if (m->items[i].separator && i) y += 9;
        if (my >= y && my < y + st->row_h) return i;
        y += st->row_h;
    }
    return -1;
}

static desk_style last_style;

void desk_menu_draw(ui_gfx *g, desk_menu *m, int mx, int my, const desk_style *st) {
    if (!m->open) return;
    last_style = *st;
    int over = item_at(m, st, mx, my);
    if (over >= 0) m->hover = over;
    ui_shadow(g, m->x, m->y + 4, m->w, m->h, st->radius, 18, st->shadow);
    ui_round(g, m->x - 1, m->y - 1, m->w + 2, m->h + 2, st->radius + 1, st->border);
    ui_round(g, m->x, m->y, m->w, m->h, st->radius, st->bg);
    float y = m->y + st->pad;
    if (m->title[0]) {
        ui_text_box(g, st->small, (ui_rect){ m->x + 14, y, m->w - 28, st->row_h }, 0, st->dim, m->title);
        y += st->row_h;
    }
    for (int i = 0; i < m->count; ++i) {
        const desk_item *it = &m->items[i];
        if (it->separator && i) {
            ui_fill(g, m->x + 10, y + 4, m->w - 20, 1, st->border);
            y += 9;
        }
        ui_rect r = { m->x + 5, y, m->w - 10, st->row_h };
        if (i == m->hover && it->enabled) ui_round(g, r.x, r.y, r.w, r.h, st->radius > 2 ? st->radius - 2 : 0, st->hover);
        uint32_t ink = it->enabled ? st->text : st->dim;
        if (it->icon) ui_icon(g, st->icons, it->icon, (ui_rect){ r.x + 6, r.y, 22, r.h }, it->checked ? st->accent : (it->enabled ? st->dim : st->border));
        if (it->checked && !it->icon) ui_icon(g, st->icons, ICON_CHECK, (ui_rect){ r.x + 6, r.y, 22, r.h }, st->accent);
        ui_text_box(g, st->font, (ui_rect){ r.x + 36, r.y, r.w - 44, r.h }, 0, ink, it->label);
        if (it->hint[0]) ui_text_box(g, st->small, (ui_rect){ r.x + 36, r.y, r.w - 46, r.h }, 2, st->dim, it->hint);
        y += st->row_h;
    }
}

int desk_menu_click(desk_menu *m, int mx, int my) {
    if (!m->open) return -1;
    int i = item_at(m, &last_style, mx, my);
    if (i < 0) {
        int inside = mx >= m->x && mx < m->x + m->w && my >= m->y && my < m->y + m->h;
        if (inside) return -2;
        m->open = 0;
        return -1;
    }
    if (!m->items[i].enabled) return -2;
    m->open = 0;
    return m->items[i].id;
}

int desk_menu_key(desk_menu *m, uint32_t code) {
    if (!m->open) return -2;
    if (code == EMURU_KEY_ESC) { m->open = 0; return -1; }
    int step = code == EMURU_KEY_DOWN ? 1 : code == EMURU_KEY_UP ? -1 : 0;
    if (step) {
        for (int k = 0; k < m->count; ++k) {
            m->hover = (m->hover + step + m->count) % m->count;
            if (m->hover < 0) m->hover = 0;
            if (m->items[m->hover].enabled) break;
        }
        return -2;
    }
    if ((code == EMURU_KEY_ENTER || code == EMURU_KEY_KPENTER) && m->hover >= 0 && m->items[m->hover].enabled) {
        m->open = 0;
        return m->items[m->hover].id;
    }
    return -2;
}

/* ---- standard desktop menus -------------------------------------------------------- */
enum {
    ID_APP = DESK_ID_BASE, ID_WIDGET = DESK_ID_BASE + 100, ID_WALL_OWN = DESK_ID_BASE + 199,
    ID_WALL = DESK_ID_BASE + 200, ID_RICE = DESK_ID_BASE + 300, ID_LOCK = DESK_ID_BASE + 400,
    ID_REBOOT, ID_OFF, ID_SETTINGS, ID_CURSOR, ID_PAGE_WIDGETS, ID_PAGE_WALL, ID_PAGE_RICE, ID_PAGE_POWER, ID_WALL_LIVE, ID_WALL_AURORA,
    ID_END
};
static const char *rice_list[] = { "ledger", "lupine", "harbor", "windows" };
static char wall_names[16][64];
static int wall_total;

static void scan_walls(void) {
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/assets", entries, 64);
    wall_total = 0;
    for (long i = 0; i < n && wall_total < 16; ++i)
        if (!strncmp(entries[i].name, "wall-", 5)) snprintf(wall_names[wall_total++], sizeof(wall_names[0]), "%s", entries[i].name);
}

static int rice_installed(const char *name) {
    static emuru_entry entries[16];
    long n = emuru_namespace_list(emuru_root_namespace(), "/system/rices", entries, 16);
    for (long i = 0; i < n; ++i) if (!strcmp(entries[i].name, name)) return 1;
    return 0;
}

static int app_index(const desk_app *apps, int n, const char *command) {
    for (int i = 0; i < n; ++i) if (!strcmp(apps[i].command, command)) return i;
    return -1;
}

void desk_menu_page(desk_menu *m, int page, const desk_app *apps, int app_count, const desk_settings *s,
                    const desk_rice_info *rice) {
    desk_menu_clear(m);
    if (page == DESK_PAGE_WIDGETS) {
        snprintf(m->title, sizeof(m->title), "Widgets");
        static const struct { const char *label; unsigned bit; } items[] = {
            { "Clock and date", DESK_W_CLOCK }, { "System readout", DESK_W_STATS },
            { "Shortcut legend", DESK_W_KEYS }, { 0, DESK_W_HERO }, { "Now playing", DESK_W_MEDIA },
            { "Counters in the top bar", DESK_W_BAR_STATS },
        };
        for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
            if (!(rice->widgets_offered & items[i].bit)) continue;
            const char *label = items[i].label ? items[i].label : (rice->hero_label ? rice->hero_label : "Artwork");
            desk_menu_add(m, ID_WIDGET + __builtin_ctz(items[i].bit), label, 0, 0)->checked = (s->widgets & items[i].bit) != 0;
        }
    } else if (page == DESK_PAGE_WALLPAPER) {
        snprintf(m->title, sizeof(m->title), "Wallpaper");
        desk_menu_add(m, ID_WALL_OWN, rice->own_wallpaper, 0, 0)->checked = !s->wallpaper[0];
        scan_walls();
        if (wall_total) {
            desk_menu_add(m, ID_WALL_LIVE, "Galaxy (live)", 0, 0)->checked = !strcmp(s->wallpaper, DESK_LIVE_GALAXY);
            desk_menu_add(m, ID_WALL_AURORA, "Aurora (live)", 0, 0)->checked = !strcmp(s->wallpaper, DESK_LIVE_AURORA);
        }
        for (int i = 0; i < wall_total; ++i) {
            char label[48], path[96];
            snprintf(label, sizeof(label), "%.*s", (int)strlen(wall_names[i]) - 9, wall_names[i] + 5);
            if (label[0] >= 'a' && label[0] <= 'z') label[0] = (char)(label[0] - 32);
            snprintf(path, sizeof(path), "/system/assets/%s", wall_names[i]);
            desk_menu_add(m, ID_WALL + i, label, 0, 0)->checked = !strcmp(path, s->wallpaper);
        }
    } else if (page == DESK_PAGE_RICE) {
        snprintf(m->title, sizeof(m->title), "Desktop");
        static const char *labels[] = { "Ledger \xe2\x80\x94 tiling, paper", "Lupine \xe2\x80\x94 tiling, dark", "Harbor \xe2\x80\x94 dock, light",
                                        "Windows \xe2\x80\x94 taskbar" };
        for (int i = 0; i < 4; ++i)
            if (rice_installed(rice_list[i])) desk_menu_add(m, ID_RICE + i, labels[i], ICON_PALETTE, 0)->checked = !strcmp(rice_list[i], rice->rice);
    } else if (page == DESK_PAGE_POWER) {
        snprintf(m->title, sizeof(m->title), "%s", desk_user());
        desk_menu_add(m, ID_LOCK, "Lock", ICON_LOCK, "super+l");
        desk_menu_add(m, ID_SETTINGS, "Settings", ICON_SETTINGS, 0);
        desk_menu_add(m, ID_REBOOT, "Restart", ICON_REFRESH, 0)->separator = 1;
        desk_menu_add(m, ID_OFF, "Shut down", ICON_POWER, 0);
    } else {
        int t = app_index(apps, app_count, "terminal"), f = app_index(apps, app_count, "files");
        if (t >= 0) desk_menu_add(m, ID_APP + t, "Terminal", ICON_TERMINAL, "super+enter");
        if (f >= 0) desk_menu_add(m, ID_APP + f, "Files", ICON_FOLDER, 0);
        desk_menu_add(m, ID_SETTINGS, "Settings", ICON_SETTINGS, 0);
        if (rice->widgets_offered) desk_menu_add(m, ID_PAGE_WIDGETS, "Widgets\xe2\x80\xa6", ICON_GRID, 0)->separator = 1;
        /* A page with a single choice on it is not offered. */
        scan_walls();
        if (wall_total) desk_menu_add(m, ID_PAGE_WALL, "Wallpaper\xe2\x80\xa6", ICON_IMAGE, 0)->separator = !rice->widgets_offered;
        desk_menu_add(m, ID_CURSOR, s->cursor_dark ? "Light cursor" : "Dark cursor", ICON_BRUSH, 0);
        int styles = 0;
        for (int i = 0; i < 4; ++i) styles += rice_installed(rice_list[i]) != 0;
        if (styles > 1) desk_menu_add(m, ID_PAGE_RICE, "Desktop style\xe2\x80\xa6", ICON_PALETTE, 0);
        desk_menu_add(m, ID_PAGE_POWER, "Lock or shut down\xe2\x80\xa6", ICON_POWER, 0)->separator = 1;
    }
}

static void write_rice_request(const char *name) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), "/home/system/.rice",
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0)
        return;
    emuru_file_write(f, 0, name, strlen(name));
    emuru_object_close(f.token);
}

int desk_menu_act(int id, desk_settings *s, const desk_app *apps, int app_count, desk_action *out) {
    memset(out, 0, sizeof(*out));
    if (id < DESK_ID_BASE || id >= ID_END) return 0;
    if (id >= ID_APP && id < ID_APP + app_count) { out->kind = DESK_ACT_LAUNCH; out->app = id - ID_APP; return 1; }
    if (id >= ID_WIDGET && id < ID_WIDGET + 16) {
        s->widgets ^= 1u << (id - ID_WIDGET);
        desk_settings_save(s);
        out->kind = DESK_ACT_PAGE;
        out->page = DESK_PAGE_WIDGETS;
        return 1;
    }
    if (id == ID_WALL_OWN || id == ID_WALL_LIVE || id == ID_WALL_AURORA || (id >= ID_WALL && id < ID_WALL + wall_total)) {
        if (id == ID_WALL_OWN) s->wallpaper[0] = 0;
        else if (id == ID_WALL_LIVE) snprintf(s->wallpaper, sizeof(s->wallpaper), "%s", DESK_LIVE_GALAXY);
        else if (id == ID_WALL_AURORA) snprintf(s->wallpaper, sizeof(s->wallpaper), "%s", DESK_LIVE_AURORA);
        else snprintf(s->wallpaper, sizeof(s->wallpaper), "/system/assets/%s", wall_names[id - ID_WALL]);
        desk_settings_save(s);
        out->kind = DESK_ACT_PAGE;
        out->page = DESK_PAGE_WALLPAPER;
        return 1;
    }
    if (id >= ID_RICE && id < ID_RICE + 4) {
        write_rice_request(rice_list[id - ID_RICE]);
        out->kind = DESK_ACT_MESSAGE;
        snprintf(out->text, sizeof(out->text), "Switching to %s\xe2\x80\xa6", rice_list[id - ID_RICE]);
        return 1;
    }
    switch (id) {
    case ID_PAGE_WIDGETS: out->kind = DESK_ACT_PAGE; out->page = DESK_PAGE_WIDGETS; break;
    case ID_PAGE_WALL: out->kind = DESK_ACT_PAGE; out->page = DESK_PAGE_WALLPAPER; break;
    case ID_PAGE_RICE: out->kind = DESK_ACT_PAGE; out->page = DESK_PAGE_RICE; break;
    case ID_PAGE_POWER: out->kind = DESK_ACT_PAGE; out->page = DESK_PAGE_POWER; break;
    case ID_CURSOR: s->cursor_dark = !s->cursor_dark; desk_settings_save(s); out->kind = DESK_ACT_SETTINGS; break;
    case ID_LOCK: out->kind = DESK_ACT_LOCK; break;
    case ID_SETTINGS: {
        int i = app_index(apps, app_count, "settings");
        if (i >= 0) { out->kind = DESK_ACT_LAUNCH; out->app = i; }
        break;
    }
    case ID_REBOOT: case ID_OFF:
        if (desk_power(id == ID_OFF ? DESK_POWER_OFF : DESK_POWER_REBOOT, out->text, sizeof(out->text)) < 0)
            out->kind = DESK_ACT_MESSAGE;
        break;
    }
    return 1;
}

/* ---- lock screen ------------------------------------------------------------------ */
int desk_lock_key(desk_lock *l, uint32_t code, uint32_t text) {
    if (!l->locked) return 0;
    size_t n = strlen(l->password);
    if (code == EMURU_KEY_ENTER || code == EMURU_KEY_KPENTER) {
        char why[96];
        if (desk_unlock(l->password, why, sizeof(why)) == 0) {
            memset(l, 0, sizeof(*l));
            return 1;
        }
        memset(l->password, 0, sizeof(l->password));
        snprintf(l->message, sizeof(l->message), "%s", why);
        size_t m = strlen(l->message);
        while (m && l->message[m - 1] == '\n') l->message[--m] = 0;
        l->shake_until = emuru_time_us() + 400000;
        return 0;
    }
    if (code == EMURU_KEY_BACKSPACE) { if (n) l->password[n - 1] = 0; return 0; }
    if (code == EMURU_KEY_ESC) { memset(l->password, 0, sizeof(l->password)); return 0; }
    if (text >= 32 && text < 127 && n + 1 < sizeof(l->password)) { l->password[n] = (char)text; l->password[n + 1] = 0; }
    l->message[0] = 0;
    return 0;
}

void desk_lock_draw(ui_gfx *g, desk_lock *l, float w, float h, const desk_style *st, ui_font *clock_font,
                    uint64_t now_us) {
    if (!st->backdrop) ui_fill(g, 0, 0, w, h, st->bg | 0xff000000u);
    time_t t = time(0);
    struct tm *tm = localtime(&t);
    char hm[16], date[48];
    strftime(hm, sizeof(hm), "%H:%M", tm);
    strftime(date, sizeof(date), "%A, %d %B", tm);
    float cy = h * 0.36f;
    ui_text_box(g, clock_font, (ui_rect){ 0, cy - 60, w, 96 }, 1, st->text, hm);
    ui_text_box(g, st->font, (ui_rect){ 0, cy + 44, w, 24 }, 1, st->dim, date);
    float fw = 300, fh = 40;
    float shake = 0;
    if (now_us < l->shake_until) shake = 8.0f * (float)((now_us / 30000) % 2 ? 1 : -1);
    float fx = (w - fw) / 2 + shake, fy = h * 0.58f;
    ui_icon(g, st->icons, ICON_PERSON, (ui_rect){ 0, fy - 74, w, 40 }, st->dim);
    ui_text_box(g, st->font, (ui_rect){ 0, fy - 36, w, 24 }, 1, st->text, desk_user());
    ui_round(g, fx - 1, fy - 1, fw + 2, fh + 2, st->radius + 1, l->message[0] ? 0xffb3261eu : st->accent);
    ui_round(g, fx, fy, fw, fh, st->radius, st->bg);
    char dots[64] = "";
    size_t n = strlen(l->password);
    for (size_t i = 0; i < n && i * 3 + 3 < sizeof(dots); ++i) strcat(dots, "\xe2\x80\xa2");
    if (n) ui_text_box(g, st->font, (ui_rect){ fx + 14, fy, fw - 28, fh }, 0, st->text, dots);
    else ui_text_box(g, st->font, (ui_rect){ fx + 14, fy, fw - 28, fh }, 0, st->dim, "password");
    ui_icon(g, st->icons, ICON_LOCK, (ui_rect){ fx + fw - 34, fy, 24, fh }, st->dim);
    if (l->message[0]) ui_text_box(g, st->small, (ui_rect){ 0, fy + fh + 10, w, 20 }, 1, 0xffb3261eu, l->message);
    else ui_text_box(g, st->small, (ui_rect){ 0, fy + fh + 10, w, 20 }, 1, st->dim, "Enter to unlock");
}

/* ---- session -------------------------------------------------------------- */
int desk_session_key(uint32_t code, uint32_t modifiers, int value) {
    if (code != EMURU_KEY_F12 || (modifiers & (EMURU_MOD_CTRL | EMURU_MOD_SHIFT)) != (EMURU_MOD_CTRL | EMURU_MOD_SHIFT))
        return 0;
    if (value == 1) ui_rice_request("tty");
    return 1;
}

/* ---- boot title ------------------------------------------------------------
 * Timeline (seconds):
 *   0.4-1.4  "This is Emuru" rises out of black, "Emuru" in white
 *   1.5-2.6  a band of light sweeps across the line
 *   2.8-3.9  "Emuru" blooms into violet; a soft glow gathers behind it
 *   4.1-4.7  the line dissolves
 *   4.6-5.6  the wordmark "emuru" rises, then "the future." beneath it
 *   6.2-7.4  title and black fade away; the desktop is underneath */
#define INTRO_SECONDS 7.4f
#define INTRO_FADE 6.2f

static float intro_clamp(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static float intro_smooth(float a, float b, float t) { float x = intro_clamp((t - a) / (b - a)); return x * x * (3 - 2 * x); }
static uint32_t intro_alpha(uint32_t c, float a) { return (c & 0x00ffffffu) | ((uint32_t)(((c >> 24) & 0xff) * intro_clamp(a) + 0.5f) << 24); }
static uint32_t intro_mix(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        float ca = (float)((a >> shift) & 0xff), cb = (float)((b >> shift) & 0xff);
        out |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << shift;
    }
    return out;
}
static float intro_spaced_width(const ui_font *f, const char *s, float spacing) {
    float w = 0;
    for (const char *p = s; *p; ++p) w += ui_text_width_n(f, p, 1) + (p[1] ? spacing : 0);
    return w;
}
static void intro_spaced(ui_gfx *g, const ui_font *f, float x, float y, uint32_t c, const char *s, float spacing) {
    for (const char *p = s; *p; ++p) x += ui_text_n(g, f, x, y, c, p, 1) + spacing;
}

void desk_intro_start(desk_intro *intro) {
    const char *flag = getenv("EMURU_INTRO");
    intro->active = flag && flag[0] == '1';
    intro->start_us = emuru_time_us();
}

int desk_intro_input(desk_intro *intro, const emuru_input_event *e) {
    if (!intro->active) return 0;
    int press = (e->kind == EMURU_INPUT_KEY || e->kind == EMURU_INPUT_BUTTON) && e->value;
    uint64_t now = emuru_time_us(), fade = (uint64_t)(INTRO_FADE * 1000000);
    if (press && now - intro->start_us < fade) intro->start_us = now - fade;
    return 1;
}

int desk_intro_draw(desk_intro *intro, ui_gfx *g, float W, float H, uint64_t now) {
    if (!intro->active) return 0;
    float t = (now - intro->start_us) / 1000000.0f;
    if (t >= INTRO_SECONDS) { intro->active = 0; return 0; }
    /* Raw families: the title looks the same under every rice. */
    ui_font *serif = ui_font_get("instrument-serif", 96), *word = ui_font_get("instrument-sans-bold", 128),
            *tag = ui_font_get("open-sans-light", 30);
    ui_fill(g, 0, 0, W, H, intro_alpha(0xff000000u, 1 - intro_smooth(INTRO_FADE, INTRO_SECONDS, t)));
    if (!serif || !word || !tag) return 1;
    float line = intro_smooth(0.4f, 1.4f, t) * (1 - intro_smooth(4.1f, 4.7f, t));
    if (line > 0.001f) {
        const char *lead = "This is ", *name = "Emuru";
        float lw = ui_text_width(serif, lead), nw = ui_text_width(serif, name);
        float x = floorf((W - lw - nw) * 0.5f);
        float y = floorf(H * 0.5f - serif->ascent * 0.6f) + (1 - intro_smooth(0.4f, 1.6f, t)) * 14;
        float bloom = intro_smooth(2.8f, 3.9f, t);
        if (bloom > 0)
            ui_shadow(g, x + lw + 10, y + 10, nw - 20, serif->line_height - 20, 40, 70 + 50 * bloom,
                      intro_alpha(0x3d9d7bffu, line * bloom));
        ui_text(g, serif, x, y, intro_alpha(0xffa3acb9u, line), lead);
        ui_text(g, serif, x + lw, y, intro_alpha(intro_mix(0xfff4f6fau, 0xffa98bffu, bloom), line), name);
        /* The sweep: three nested strips of light, clipped over the text. */
        float sweep = (t - 1.5f) / 1.1f;
        if (sweep > 0 && sweep < 1) {
            float cx = x - 120 + (lw + nw + 240) * (sweep * sweep * (3 - 2 * sweep));
            static const float widths[3] = { 90, 46, 16 };
            static const float strength[3] = { 0.27f, 0.47f, 0.9f };
            for (int k = 0; k < 3; ++k) {
                ui_clip_push(g, cx - widths[k] * 0.5f, y - 8, widths[k], (float)serif->line_height + 16);
                ui_text(g, serif, x, y, intro_alpha(0xffffffffu, strength[k] * line), lead);
                ui_text(g, serif, x + lw, y, intro_alpha(0xffffffffu, strength[k] * line), name);
                ui_clip_pop(g);
            }
        }
    }
    float mark = intro_smooth(4.6f, 5.4f, t) * (1 - intro_smooth(INTRO_FADE, 7.0f, t));
    if (mark > 0.001f) {
        float ww = ui_text_width(word, "emuru");
        float y = floorf(H * 0.5f - word->ascent * 0.75f) + (1 - intro_smooth(4.6f, 5.6f, t)) * 18;
        ui_shadow(g, (W - ww) * 0.5f + 20, y + 20, ww - 40, word->line_height - 40, 50, 110, intro_alpha(0x2e9d7bffu, mark));
        ui_text(g, word, floorf((W - ww) * 0.5f), y, intro_alpha(0xffb9a1ffu, mark), "emuru");
        float tagline = intro_smooth(5.0f, 5.8f, t) * (1 - intro_smooth(INTRO_FADE, 7.0f, t));
        float tw = intro_spaced_width(tag, "the future.", 6);
        intro_spaced(g, tag, floorf((W - tw) * 0.5f), y + word->line_height + 6, intro_alpha(0xffa3acb9u, tagline),
                     "the future.", 6);
    }
    return 1;
}
