/* tac - print lines in reverse order. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) argv[argc++] = (char *)"-";
    for (int i = 1; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "tac");
        if (!f) continue;
        size_t cap = 64, n = 0;
        char **lines = malloc(cap * sizeof(char *));
        char *line = 0; size_t lcap = 0; long len;
        while ((len = cu_read_line(&line, &lcap, f)) > 0) {
            if (n == cap) { cap *= 2; lines = realloc(lines, cap * sizeof(char *)); }
            lines[n++] = strdup(line);
        }
        free(line);
        while (n) { fputs(lines[--n], stdout); free(lines[n]); }
        free(lines);
        if (f != stdin) fclose(f);
    }
    return 0;
}
