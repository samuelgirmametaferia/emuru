/* sort - sort lines. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static int numeric, reverse_order, unique, ignore_case, key_field = 0, human_numeric;
static char separator;

static const char *field_of(const char *line) {
    if (!key_field) return line;
    int f = 1;
    const char *p = line;
    while (f < key_field) {
        if (separator) { while (*p && *p != separator) ++p; if (*p) ++p; }
        else { while (*p == ' ' || *p == '\t') ++p; while (*p && *p != ' ' && *p != '\t') ++p; }
        ++f;
    }
    if (!separator) while (*p == ' ' || *p == '\t') ++p;
    return p;
}

static double human_value(const char *s) {
    char *end;
    double v = strtod(s, &end);
    switch (toupper((unsigned char)*end)) {
    case 'K': v *= 1024; break; case 'M': v *= 1048576.0; break; case 'G': v *= 1073741824.0; break;
    case 'T': v *= 1099511627776.0; break; default: break;
    }
    return v;
}

static int compare(const void *a, const void *b) {
    const char *x = field_of(*(char *const *)a), *y = field_of(*(char *const *)b);
    int r;
    if (numeric || human_numeric) {
        double dx = human_numeric ? human_value(x) : strtod(x, 0), dy = human_numeric ? human_value(y) : strtod(y, 0);
        r = dx < dy ? -1 : dx > dy;
    } else if (ignore_case) r = emuru_strcasecmp(x, y);
    else r = strcmp(x, y);
    if (r == 0 && !unique) r = strcmp(*(char *const *)a, *(char *const *)b);
    return reverse_order ? -r : r;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: sort [-nrufhb] [-k N] [-t SEP] [file...]\n")) return 0;
    int c, status = 0;
    while ((c = cu_getopt(argc, argv, "nrufhbk:t:")) != -1) {
        if (c == 'n') numeric = 1; else if (c == 'r') reverse_order = 1; else if (c == 'u') unique = 1;
        else if (c == 'f') ignore_case = 1; else if (c == 'h') human_numeric = 1; else if (c == 'b') continue;
        else if (c == 'k') key_field = atoi(cu_optarg); else if (c == 't') separator = cu_optarg[0]; else return 2;
    }
    if (cu_optind == argc) argv[argc++] = (char *)"-";
    size_t cap = 256, count = 0;
    char **lines = malloc(cap * sizeof(char *));
    for (int i = cu_optind; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "sort");
        if (!f) { status = 2; continue; }
        char *line = 0; size_t lcap = 0; long len;
        while ((len = cu_read_line(&line, &lcap, f)) > 0) {
            if (line[len - 1] == '\n') line[len - 1] = 0;
            if (count == cap) { cap *= 2; lines = realloc(lines, cap * sizeof(char *)); }
            lines[count++] = strdup(line);
        }
        free(line);
        if (f != stdin) fclose(f);
    }
    qsort(lines, count, sizeof(char *), compare);
    for (size_t i = 0; i < count; ++i) {
        if (unique && i && compare(&lines[i - 1], &lines[i]) == 0) continue;
        puts(lines[i]);
    }
    return status;
}
