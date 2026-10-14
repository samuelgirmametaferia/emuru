/* nl - number lines. */
#include "cu.h"
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 2) argv[argc++] = (char *)"-";
    long n = 0;
    for (int i = 1; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "nl");
        if (!f) continue;
        char *line = 0; size_t cap = 0; long len;
        while ((len = cu_read_line(&line, &cap, f)) > 0) {
            if (len > 1 || line[0] != '\n') printf("%6ld\t%s", ++n, line); else printf("      \t\n");
        }
        free(line);
        if (f != stdin) fclose(f);
    }
    return 0;
}
