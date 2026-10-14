/* rev - reverse each line. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_optind == 0) cu_optind = 1;
    if (argc < 2) argv[argc++] = (char *)"-";
    for (int i = 1; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "rev");
        if (!f) continue;
        char *line = 0; size_t cap = 0; long len;
        while ((len = cu_read_line(&line, &cap, f)) > 0) {
            if (line[len - 1] == '\n') line[--len] = 0;
            for (long a = 0, b = len - 1; a < b; ++a, --b) { char t = line[a]; line[a] = line[b]; line[b] = t; }
            puts(line);
        }
        free(line);
        if (f != stdin) fclose(f);
    }
    return 0;
}
