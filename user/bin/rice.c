/* rice - desktops ("rices") are packages, not part of the system.
 *
 *   rice              list installed rices, marking the active one
 *   rice NAME         switch: init replaces the whole session in place
 *   rice --json       for agents */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static void current(char *out, size_t n) {
    out[0] = 0;
    char *t = cu_read_file("/home/system/.rice", 0);
    if (!t) t = cu_read_file("/system/rice/default", 0);
    if (t) { snprintf(out, n, "%.*s", (int)strcspn(t, "\r\n "), t); free(t); }
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: rice [NAME] [--json]\n")) return 0;
    char active[48];
    current(active, sizeof(active));
    cu_entry *list;
    int n = cu_list("/system/rices", &list);
    if (n < 0) { cu_error("rice", "no rices installed"); return 1; }
    int json = argc > 1 && !strcmp(argv[1], "--json");
    if (argc == 1 || json) {
        if (json) printf("{\"active\": \"%s\", \"rices\": [", active);
        for (int i = 0; i < n; ++i) {
            char path[160], desc[200] = "";
            snprintf(path, sizeof(path), "/system/rices/%s/rice.ini", list[i].name);
            char *ini = cu_read_file(path, 0);
            const char *d = ini ? strstr(ini, "description=") : 0;
            if (d) snprintf(desc, sizeof(desc), "%.*s", (int)strcspn(d + 12, "\r\n"), d + 12);
            if (json) printf("%s{\"name\": \"%s\", \"description\": \"%s\"}", i ? ", " : "", list[i].name, desc);
            else printf("%s %-9s %s\n", strcmp(list[i].name, active) ? " " : "*", list[i].name, desc);
            free(ini);
        }
        if (json) printf("]}\n");
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        if (strcmp(list[i].name, argv[1])) continue;
        if (!strcmp(active, argv[1])) { printf("%s is already active\n", argv[1]); return 0; }
        if (cu_write_file("/home/system/.rice", argv[1], strlen(argv[1]), 0)) { cu_error("rice", "cannot request the switch"); return 1; }
        printf("switching to %s: init replaces the desktop session\n", argv[1]);
        return 0;
    }
    cu_error("rice", "no rice named '%s' (try: rice)", argv[1]);
    return 1;
}
