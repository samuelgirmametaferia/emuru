/* Rice theme loading: /system/rices/<name>/theme.ini selected by
 * /home/system/.rice (user choice) or /system/rice/default (build default). */
#include "ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>

static ui_theme theme;
static int loaded;

static char *slurp(const char *path, size_t *size) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f) < 0) return 0;
    size_t cap = 4096, n = 0;
    char *d = malloc(cap);
    for (;;) {
        if (n + 1024 + 1 > cap) { cap *= 2; d = realloc(d, cap); }
        long r = emuru_file_read(f, n, d + n, 1024);
        if (r <= 0) break;
        n += (size_t)r;
        if (r < 1024) break;
    }
    emuru_object_close(f.token);
    d[n] = 0;
    if (size) *size = n;
    return d;
}

static uint32_t hex(const char *s) { return (uint32_t)strtoul(s, 0, 16); }
static uint32_t rgb(const char *s) { return 0xff000000u | hex(s); }

static void defaults(ui_theme *t) {
    memset(t, 0, sizeof(*t));
    snprintf(t->name, sizeof(t->name), "default");
    t->bg = 0xffffffff; t->surface = 0xfff2f2f2; t->panel = 0xfff5f6f7; t->text = 0xff000000;
    t->dim = 0xff5d5d5d; t->border = 0xffcccccc; t->accent = 0xff0078d7; t->accent_text = 0xffffffff;
    t->hover = 0xffe5f3ff; t->danger = 0xffe81123; t->ok = 0xff107c10; t->warn = 0xffffb900;
    t->radius = 0;
    snprintf(t->font_ui, sizeof(t->font_ui), "open-sans");
    snprintf(t->font_ui_bold, sizeof(t->font_ui_bold), "open-sans-semibold");
    snprintf(t->font_display, sizeof(t->font_display), "open-sans-light");
    snprintf(t->font_mono, sizeof(t->font_mono), "jetbrains-mono");
    snprintf(t->font_mono_bold, sizeof(t->font_mono_bold), "jetbrains-mono-bold");
    snprintf(t->font_icons, sizeof(t->font_icons), "icons");
}

static void parse(ui_theme *t, char *text) {
    char *save = text, *line;
    while ((line = strtok(save, "\n"))) {
        save = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *key = line, *value = eq + 1;
        size_t n = strlen(value);
        while (n && (value[n - 1] == '\r' || value[n - 1] == ' ')) value[--n] = 0;
        if (!strcmp(key, "name")) snprintf(t->name, sizeof(t->name), "%s", value);
        else if (!strcmp(key, "dark")) t->dark = atoi(value);
        else if (!strcmp(key, "bg")) t->bg = rgb(value);
        else if (!strcmp(key, "surface")) t->surface = rgb(value);
        else if (!strcmp(key, "panel")) t->panel = rgb(value);
        else if (!strcmp(key, "text")) t->text = rgb(value);
        else if (!strcmp(key, "dim")) t->dim = rgb(value);
        else if (!strcmp(key, "border")) t->border = rgb(value);
        else if (!strcmp(key, "accent")) t->accent = rgb(value);
        else if (!strcmp(key, "accent_text")) t->accent_text = rgb(value);
        else if (!strcmp(key, "hover")) t->hover = rgb(value);
        else if (!strcmp(key, "danger")) t->danger = rgb(value);
        else if (!strcmp(key, "ok")) t->ok = rgb(value);
        else if (!strcmp(key, "warn")) t->warn = rgb(value);
        else if (!strcmp(key, "text_bias")) t->text_bias = (float)atof(value);
        else if (!strcmp(key, "radius")) t->radius = (float)atof(value);
        else if (!strcmp(key, "font.ui")) snprintf(t->font_ui, sizeof(t->font_ui), "%s", value);
        else if (!strcmp(key, "font.ui_bold")) snprintf(t->font_ui_bold, sizeof(t->font_ui_bold), "%s", value);
        else if (!strcmp(key, "font.display")) snprintf(t->font_display, sizeof(t->font_display), "%s", value);
        else if (!strcmp(key, "font.mono")) snprintf(t->font_mono, sizeof(t->font_mono), "%s", value);
        else if (!strcmp(key, "font.mono_bold")) snprintf(t->font_mono_bold, sizeof(t->font_mono_bold), "%s", value);
        else if (!strcmp(key, "font.icons")) snprintf(t->font_icons, sizeof(t->font_icons), "%s", value);
        else if (!strncmp(key, "map.", 4) && t->map_count < 128) {
            t->map[t->map_count].from = hex(key + 4) & 0xffffff;
            t->map[t->map_count].to = hex(value) & 0xffffff;
            t->map_count++;
        }
    }
}

const ui_theme *ui_theme_get(void) {
    if (loaded) return &theme;
    loaded = 1;
    defaults(&theme);
    char name[48] = "";
    char *choice = slurp("/home/system/.rice", 0);
    if (!choice) choice = slurp("/system/rice/default", 0);
    if (choice) {
        snprintf(name, sizeof(name), "%s", choice);
        for (char *p = name; *p; ++p) if (*p == '\n' || *p == '\r' || *p == ' ') *p = 0;
        free(choice);
    }
    if (name[0]) {
        char path[96];
        snprintf(path, sizeof(path), "/system/rices/%s/theme.ini", name);
        char *ini = slurp(path, 0);
        if (ini) { parse(&theme, ini); free(ini); }
    }
    return &theme;
}

static int remap_mode = 1;
void ui_theme_remap(int mode) { remap_mode = mode; }

uint32_t ui_theme_color(uint32_t argb) {
    if (remap_mode == 0) return argb;
    const ui_theme *t = ui_theme_get();
    uint32_t key = argb & 0xffffff;
    for (int i = 0; i < t->map_count; ++i) {
        if (t->map[i].from != key) continue;
        if (remap_mode == 2) {          /* accents only: skip neutral entries */
            int mr = (key >> 16) & 0xff, mg = (key >> 8) & 0xff, mb = key & 0xff;
            int mhi = mr > mg ? (mr > mb ? mr : mb) : (mg > mb ? mg : mb);
            int mlo = mr < mg ? (mr < mb ? mr : mb) : (mg < mb ? mg : mb);
            if (mhi - mlo < 26) break;
        }
        return (argb & 0xff000000u) | t->map[i].to;
    }
    if (!t->dark || remap_mode != 1) return argb;
    /* Dark rice, colour not in the explicit map: invert neutrals and sink
     * light tints so light-themed apps stay readable instead of glaring. */
    int r = (key >> 16) & 0xff, g = (key >> 8) & 0xff, b = key & 0xff;
    int hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int lo = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int y = (r * 54 + g * 183 + b * 19) >> 8;
    if (hi - lo < 26) {                      /* neutral: invert into [0x12, 0xea] */
        int v = 0x12 + ((255 - y) * (0xea - 0x12)) / 255;
        return (argb & 0xff000000u) | ((uint32_t)(v + 2) << 16) | ((uint32_t)v << 8) | (uint32_t)(v > 2 ? v - 2 : v);
    }
    if (y > 150) {                           /* light tint (selection, hover): darken, keep hue */
        int k = 255 - (y - 150) * 2;         /* 255..~45 */
        if (k < 40) k = 40;
        int nr = r * k / 255 * 55 / 100, ng = g * k / 255 * 55 / 100, nb = b * k / 255 * 55 / 100;
        return (argb & 0xff000000u) | ((uint32_t)nr << 16) | ((uint32_t)ng << 8) | (uint32_t)nb;
    }
    return argb;
}

/* ---- rice switching ----------------------------------------------------- */
/* The rice the user asked for (written by Settings or the palette), or 0. */
int ui_rice_requested(char *out, size_t size) {
    char *choice = slurp("/home/system/.rice", 0);
    if (!choice) return 0;
    for (char *p = choice; *p; ++p) if (*p == '\n' || *p == '\r' || *p == ' ') *p = 0;
    int ok = choice[0] != 0;
    if (ok) snprintf(out, size, "%s", choice);
    free(choice);
    return ok;
}

int ui_rice_request(const char *name) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), "/home/system/.rice",
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) return -1;
    long n = emuru_file_write(f, 0, name, strlen(name));
    emuru_object_close(f.token);
    return n == (long)strlen(name) ? 0 : -1;
}
