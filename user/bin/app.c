/* app - the app registry: what each app declares about itself.
 *
 *   app                 list installed apps
 *   app --json          the same, for agents
 *   app info NAME       name, description, category, icon, declared grants
 *   app open NAME [ARGS]  start it with the grants it declares
 *   app for PATH        which app opens this file (manifests declare opens=)
 *   app file PATH       open the file with that app
 *
 * Apps declare themselves in /system/apps/NAME.app; every rice and this tool
 * read the same manifests (desk.h). */
#include "cu.h"
#include <string.h>
#include "../ui/desk.h"

static desk_app apps[DESK_MAX_APPS];

static void grants_text(unsigned g, char *out, size_t n) {
    out[0] = 0;
    static const struct { unsigned bit; const char *name; } names[] = {
        { EMURU_GRANT_FILES_READ, "files-read" }, { EMURU_GRANT_FILES_WRITE, "files-write" },
        { EMURU_GRANT_LAUNCHER, "launcher" }, { EMURU_GRANT_ARK, "ark" }, { EMURU_GRANT_TRACE, "trace" },
        { EMURU_GRANT_INPUT, "input" },
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (g & names[i].bit) { if (out[0]) strncat(out, ",", n - strlen(out) - 1); strncat(out, names[i].name, n - strlen(out) - 1); }
    if (!out[0]) snprintf(out, n, "none");
}

static int find(int count, const char *name) {
    for (int i = 0; i < count; ++i)
        if (!strcmp(apps[i].command, name) || !emuru_strcasecmp(apps[i].name, name)) return i;
    return -1;
}

int main(int argc, char **argv) {
    static const char usage[] = "usage: app [--json] | app info NAME | app open NAME [ARGS...] | app for PATH | app file PATH\n";
    if (cu_help(argc, argv, usage)) return 0;
    int count = desk_apps_load(apps, DESK_MAX_APPS);
    char g[96];
    if (argc == 1 || !strcmp(argv[1], "--json")) {
        int json = argc > 1;
        if (json) printf("[");
        for (int i = 0; i < count; ++i) {
            grants_text(apps[i].grants, g, sizeof(g));
            if (json)
                printf("%s{\"command\": \"%s\", \"name\": \"%s\", \"category\": \"%s\", \"exec\": \"%s\", \"grants\": \"%s\", \"description\": \"%s\"}",
                       i ? ", " : "", apps[i].command, apps[i].name, apps[i].category, apps[i].exec, g, apps[i].description);
            else
                printf("%s%-10s%s %-14s %s\n", cu_tty() ? CU_BOLD : "", apps[i].command, cu_tty() ? CU_RESET : "", apps[i].name,
                       apps[i].description);
        }
        if (json) printf("]\n");
        return 0;
    }
    if (argc < 3) { fputs(usage, stderr); return 2; }
    if (!strcmp(argv[1], "for") || !strcmp(argv[1], "file")) {
        char path[256];
        cu_resolve(argv[2], path, sizeof(path));
        int h = desk_app_for(path, apps, count);
        if (h < 0) { cu_error("app", "no app declares it opens %s", path); return 1; }
        if (!strcmp(argv[1], "for")) { printf("%s\t%s\n", apps[h].command, apps[h].name); return 0; }
        int kind = cu_stat(path, 0);
        if (kind == 0) { cu_error("app", "%s: no such file", path); return 1; }
        if (kind == 1) { cu_error("app", "%s is a folder (try: app open files %s)", path, path); return 1; }
        emuru_process p;
        long r = desk_open_file(path, &p);
        if (r < 0) { cu_error("app", "%s: cannot start %s (%ld)", path, apps[h].name, r); return 1; }
        emuru_object_close(p.output.token);
        if (p.control) emuru_object_close(p.control);
        printf("opened %s in %s (pid %llu)\n", path, apps[h].name, (unsigned long long)p.pid);
        return 0;
    }
    int i = find(count, argv[2]);
    if (i < 0) { cu_error("app", "no app named '%s' (try: app)", argv[2]); return 1; }
    if (!strcmp(argv[1], "info")) {
        grants_text(apps[i].grants, g, sizeof(g));
        printf("%s\n  %s\n  command   %s\n  program   %s\n  category  %s\n  keywords  %s\n  grants    %s\n  opens     %s\n",
               apps[i].name, apps[i].description, apps[i].command, apps[i].exec, apps[i].category, apps[i].keywords, g,
               apps[i].opens[0] ? apps[i].opens : "-");
        return 0;
    }
    if (!strcmp(argv[1], "open")) {
        char args[1024] = "";
        for (int k = 3; k < argc; ++k) { if (args[0]) strcat(args, " "); cu_quote_append(args, sizeof(args), argv[k]); }
        emuru_process p;
        long r = desk_launch(&apps[i], args, &p);
        if (r < 0) { cu_error("app", "%s: cannot start (%ld)", apps[i].name, r); return 1; }
        emuru_object_close(p.output.token);
        if (p.control) emuru_object_close(p.control);
        printf("opened %s (pid %llu)\n", apps[i].name, (unsigned long long)p.pid);
        return 0;
    }
    fputs(usage, stderr);
    return 2;
}
