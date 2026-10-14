/* du - estimate space used by a tree. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static int human, summary, all_files, max_depth = 1 << 30;

static void show(uint64_t bytes, const char *name) {
    char text[24];
    if (human) cu_human(bytes, text, sizeof(text));
    else snprintf(text, sizeof(text), "%llu", (unsigned long long)((bytes + 1023) / 1024));
    printf("%s\t%s\n", text, name);
}

static uint64_t walk(const char *shown, const char *abs, int depth) {
    uint64_t size = 0;
    int kind = cu_stat(abs, &size);
    if (kind != 1) return size;
    cu_entry *list;
    int n = cu_list(abs, &list);
    uint64_t total = 0;
    for (int i = 0; i < n; ++i) {
        char child[CU_PATH], child_shown[CU_PATH];
        cu_join(child, sizeof(child), abs, list[i].name);
        cu_join(child_shown, sizeof(child_shown), shown, list[i].name);
        uint64_t sub = list[i].dir ? walk(child_shown, child, depth + 1) : list[i].size;
        if (!list[i].dir && all_files && !summary && depth + 1 <= max_depth) show(sub, child_shown);
        total += sub;
    }
    if (n > 0) free(list);
    if (!summary && depth <= max_depth) show(total, shown);
    return total;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: du [-hsa] [-d depth] [path...]\n")) return 0;
    int c;
    while ((c = cu_getopt(argc, argv, "hsad:")) != -1) {
        if (c == 'h') human = 1; else if (c == 's') summary = 1; else if (c == 'a') all_files = 1;
        else if (c == 'd') max_depth = atoi(cu_optarg); else return 2;
    }
    if (cu_optind == argc) argv[argc++] = (char *)".";
    for (int i = cu_optind; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs)) || !cu_stat(abs, 0)) { cu_error("du", "cannot access '%s'", argv[i]); continue; }
        uint64_t total = walk(argv[i], abs, 0);
        if (summary) show(total, argv[i]);
    }
    return 0;
}
