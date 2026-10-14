/* cut - select fields or characters. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

typedef struct { int lo, hi; } range;
static range ranges[32];
static int range_count;

static void parse_ranges(const char *list) {
    while (*list && range_count < 32) {
        int lo = 1, hi = 1 << 30;
        char *end;
        if (*list != '-') lo = (int)strtol(list, &end, 10); else end = (char *)list;
        list = end;
        if (*list == '-') { ++list; if (*list >= '0' && *list <= '9') hi = (int)strtol(list, (char **)&list, 10); }
        else hi = lo;
        ranges[range_count++] = (range){ lo, hi };
        if (*list == ',') ++list;
    }
}

static int selected(int index) {
    for (int i = 0; i < range_count; ++i) if (index >= ranges[i].lo && index <= ranges[i].hi) return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: cut (-f LIST | -c LIST) [-d DELIM] [-s] [file...]\n")) return 0;
    char delim = '\t';
    int fields = 0, chars = 0, only_delimited = 0, c, status = 0;
    while ((c = cu_getopt(argc, argv, "f:c:d:s")) != -1) {
        if (c == 'f') { fields = 1; parse_ranges(cu_optarg); }
        else if (c == 'c') { chars = 1; parse_ranges(cu_optarg); }
        else if (c == 'd') delim = cu_optarg[0]; else if (c == 's') only_delimited = 1; else return 2;
    }
    if (!fields && !chars) { cu_error("cut", "you must specify a list of fields or characters"); return 2; }
    if (cu_optind == argc) argv[argc++] = (char *)"-";
    for (int i = cu_optind; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "cut");
        if (!f) { status = 1; continue; }
        char *line = 0; size_t cap = 0; long len;
        while ((len = cu_read_line(&line, &cap, f)) > 0) {
            if (line[len - 1] == '\n') line[--len] = 0;
            if (chars) {
                for (long k = 0; k < len; ++k) if (selected((int)k + 1)) putchar(line[k]);
                putchar('\n');
                continue;
            }
            if (!strchr(line, delim)) { if (!only_delimited) puts(line); continue; }
            int index = 1, first = 1;
            char *p = line;
            for (;;) {
                char *end = strchr(p, delim);
                if (selected(index)) {
                    if (!first) putchar(delim);
                    first = 0;
                    if (end) fwrite(p, 1, (size_t)(end - p), stdout); else fputs(p, stdout);
                }
                if (!end) break;
                p = end + 1;
                ++index;
            }
            putchar('\n');
        }
        free(line);
        if (f != stdin) fclose(f);
    }
    return status;
}
