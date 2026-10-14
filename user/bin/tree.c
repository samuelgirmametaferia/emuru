/* tree - draw a directory tree. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static int show_all, dirs_only, max_depth = 64, color, dir_count, file_count;

static void walk(const char *abs, const char *prefix, int depth) {
    if (depth >= max_depth) return;
    cu_entry *list;
    int n = cu_list(abs, &list);
    if (n < 0) return;
    int kept = 0;
    for (int i = 0; i < n; ++i) {
        if (list[i].name[0] == '.' && !show_all) continue;
        if (dirs_only && !list[i].dir) continue;
        list[kept++] = list[i];
    }
    for (int i = 0; i < kept; ++i) {
        int last = i == kept - 1;
        printf("%s%s", prefix, last ? "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 " : "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80 ");
        if (list[i].dir) { printf("%s%s%s\n", color ? CU_BOLD CU_BLUE : "", list[i].name, color ? CU_RESET : ""); ++dir_count; }
        else { printf("%s\n", list[i].name); ++file_count; }
        if (list[i].dir) {
            char child[CU_PATH], next[512];
            cu_join(child, sizeof(child), abs, list[i].name);
            snprintf(next, sizeof(next), "%s%s", prefix, last ? "    " : "\xe2\x94\x82   ");
            walk(child, next, depth + 1);
        }
    }
    free(list);
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: tree [-ad] [-L depth] [directory...]\n")) return 0;
    int c;
    while ((c = cu_getopt(argc, argv, "adL:")) != -1) {
        if (c == 'a') show_all = 1; else if (c == 'd') dirs_only = 1;
        else if (c == 'L') max_depth = atoi(cu_optarg);
        else return 2;
    }
    color = cu_tty();
    if (cu_optind == argc) argv[argc++] = (char *)".";
    for (int i = cu_optind; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs)) || cu_stat(abs, 0) != 1) { cu_error("tree", "%s: not a directory", argv[i]); continue; }
        printf("%s%s%s\n", color ? CU_BOLD CU_BLUE : "", argv[i], color ? CU_RESET : "");
        walk(abs, "", 0);
    }
    printf("\n%d director%s, %d file%s\n", dir_count, dir_count == 1 ? "y" : "ies", file_count, file_count == 1 ? "" : "s");
    return 0;
}
