/* uniq - collapse adjacent duplicate lines. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: uniq [-cdui] [file]\n")) return 0;
    int count = 0, dups = 0, uniques = 0, icase = 0, c;
    while ((c = cu_getopt(argc, argv, "cdui")) != -1) {
        if (c == 'c') count = 1; else if (c == 'd') dups = 1; else if (c == 'u') uniques = 1; else if (c == 'i') icase = 1; else return 2;
    }
    FILE *f = cu_open_input(cu_optind < argc ? argv[cu_optind] : "-", "uniq");
    if (!f) return 1;
    char *line = 0, *prev = 0; size_t cap = 0; long len, run = 0;
#define FLUSH() do { if (prev && ((!dups && !uniques) || (dups && run > 1) || (uniques && run == 1))) { \
        if (count) printf("%7ld ", run); puts(prev); } } while (0)
    while ((len = cu_read_line(&line, &cap, f)) > 0) {
        if (line[len - 1] == '\n') line[len - 1] = 0;
        if (prev && !(icase ? emuru_strcasecmp(prev, line) : strcmp(prev, line))) { ++run; continue; }
        FLUSH();
        free(prev);
        prev = strdup(line);
        run = 1;
    }
    FLUSH();
    return 0;
}
