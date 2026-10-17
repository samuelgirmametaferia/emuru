/* desk - the desktop settings every rice and app shares (desk.h).
 *
 *   desk                      show all settings
 *   desk --json               the same, for agents
 *   desk wallpaper NAME|PATH|default
 *   desk widgets clock,stats,keys,hero,media,bar-stats | none
 *   desk widget NAME on|off
 *   desk cursor light|dark
 *   desk workspaces dynamic|1..9
 *   desk click single|double  [MS]
 *   desk wallpapers           the installed collection
 *
 * Changes are written to ~/.config/desktop.ini; the running rice applies them
 * within a second and a half. No restart. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include "../ui/desk.h"

static const struct { const char *name; unsigned bit; } widgets[] = {
    { "clock", DESK_W_CLOCK }, { "stats", DESK_W_STATS }, { "keys", DESK_W_KEYS },
    { "hero", DESK_W_HERO }, { "media", DESK_W_MEDIA }, { "bar-stats", DESK_W_BAR_STATS },
};
#define NW (int)(sizeof(widgets) / sizeof(widgets[0]))

static const char *wall_name(const char *path, char *out, size_t n) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!strncmp(base, "wall-", 5)) base += 5;
    snprintf(out, n, "%s", base);
    char *dot = strstr(out, ".img");
    if (dot) *dot = 0;
    return out;
}

static void show(const desk_settings *s, int json) {
    char wall[64];
    if (!strcmp(s->wallpaper, DESK_LIVE_GALAXY)) snprintf(wall, sizeof(wall), "galaxy (live)");
    else if (!strcmp(s->wallpaper, DESK_LIVE_AURORA)) snprintf(wall, sizeof(wall), "aurora (live)");
    else if (s->wallpaper[0]) wall_name(s->wallpaper, wall, sizeof(wall)); else snprintf(wall, sizeof(wall), "default");
    if (json) {
        printf("{\"wallpaper\": \"%s\", \"wallpaper_path\": \"%s\", \"widgets\": [", wall, s->wallpaper);
        int first = 1;
        for (int i = 0; i < NW; ++i) if (s->widgets & widgets[i].bit) { printf("%s\"%s\"", first ? "" : ", ", widgets[i].name); first = 0; }
        printf("], \"cursor\": \"%s\", \"workspaces\": %s%d%s, \"single_click\": %s, \"double_click_ms\": %d}\n",
               s->cursor_dark ? "dark" : "light", s->workspaces ? "" : "\"", s->workspaces, s->workspaces ? "" : "\"",
               s->tap_to_click ? "true" : "false", s->double_click_ms);
        return;
    }
    printf("wallpaper     %s\nwidgets       ", wall);
    int any = 0;
    for (int i = 0; i < NW; ++i) if (s->widgets & widgets[i].bit) { printf("%s%s", any ? ", " : "", widgets[i].name); any = 1; }
    printf("%s\ncursor        %s\n", any ? "" : "none", s->cursor_dark ? "dark" : "light");
    if (s->workspaces) printf("workspaces    %d\n", s->workspaces); else printf("workspaces    dynamic\n");
    printf("click         %s (double click within %d ms)\n", s->tap_to_click ? "single opens" : "double opens", s->double_click_ms);
}

static int widget_bit(const char *name) {
    for (int i = 0; i < NW; ++i) if (!strcmp(widgets[i].name, name)) return (int)widgets[i].bit;
    return 0;
}

int main(int argc, char **argv) {
    static const char usage[] =
        "usage: desk [--json] | desk wallpaper NAME|PATH|default | desk wallpapers\n"
        "       desk widgets LIST|none | desk widget NAME on|off | desk cursor light|dark\n"
        "       desk workspaces dynamic|1..9 | desk click single|double [MS]\n";
    if (cu_help(argc, argv, usage)) return 0;
    desk_settings s;
    desk_settings_load(&s, 0);
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "--json"))) { show(&s, argc == 2); return 0; }
    const char *what = argv[1];
    if (!strcmp(what, "wallpapers")) {
        static emuru_entry e[64];
        long n = emuru_namespace_list(emuru_root_namespace(), "/system/assets", e, 64);
        for (long i = 0; i < n; ++i) if (!strncmp(e[i].name, "wall-", 5)) { char w[64]; puts(wall_name(e[i].name, w, sizeof(w))); }
        puts("galaxy (live, drawn on the GPU)");
        puts("aurora (live, drawn on the GPU)");
        return 0;
    }
    if (argc < 3) { fputs(usage, stderr); return 2; }
    const char *value = argv[2];
    if (!strcmp(what, "wallpaper")) {
        if (!strcmp(value, "default") || !strcmp(value, "none")) s.wallpaper[0] = 0;
        else if (!strcmp(value, "galaxy") || !strcmp(value, "live")) snprintf(s.wallpaper, sizeof(s.wallpaper), "%s", DESK_LIVE_GALAXY);
        else if (!strcmp(value, "aurora")) snprintf(s.wallpaper, sizeof(s.wallpaper), "%s", DESK_LIVE_AURORA);
        else if (value[0] == '/' || strchr(value, '.')) {
            char abs[CU_PATH];
            if (cu_resolve(value, abs, sizeof(abs)) || cu_stat(abs, 0) != 2) { cu_error("desk", "%s: no such image", value); return 1; }
            snprintf(s.wallpaper, sizeof(s.wallpaper), "%s", abs);
        } else {
            char path[128];
            snprintf(path, sizeof(path), "/system/assets/wall-%s.img", value);
            if (cu_stat(path, 0) != 2) { cu_error("desk", "no wallpaper named '%s' (see: desk wallpapers)", value); return 1; }
            snprintf(s.wallpaper, sizeof(s.wallpaper), "%s", path);
        }
    } else if (!strcmp(what, "widgets")) {
        s.widgets = 0;
        if (strcmp(value, "none")) {
            char list[128];
            snprintf(list, sizeof(list), "%s", value);
            for (char *w = strtok(list, ","); w; w = strtok(0, ",")) {
                int bit = widget_bit(w);
                if (!bit) { cu_error("desk", "unknown widget '%s'", w); return 2; }
                s.widgets |= (unsigned)bit;
            }
        }
    } else if (!strcmp(what, "widget")) {
        int bit = widget_bit(value);
        if (!bit || argc < 4) { cu_error("desk", "usage: desk widget NAME on|off"); return 2; }
        if (!strcmp(argv[3], "on")) s.widgets |= (unsigned)bit; else s.widgets &= ~(unsigned)bit;
    } else if (!strcmp(what, "cursor")) {
        s.cursor_dark = !strcmp(value, "dark");
    } else if (!strcmp(what, "workspaces")) {
        s.workspaces = !strcmp(value, "dynamic") ? 0 : atoi(value);
        if (s.workspaces < 0 || s.workspaces > 9) { cu_error("desk", "workspaces: dynamic or 1..9"); return 2; }
    } else if (!strcmp(what, "click")) {
        s.tap_to_click = !strcmp(value, "single");
        if (argc > 3) s.double_click_ms = atoi(argv[3]);
        if (s.double_click_ms < 150 || s.double_click_ms > 900) s.double_click_ms = 450;
    } else {
        fputs(usage, stderr);
        return 2;
    }
    if (desk_settings_save(&s) < 0) { cu_error("desk", "cannot write %s", DESK_SETTINGS_PATH); return 1; }
    show(&s, 0);
    return 0;
}
