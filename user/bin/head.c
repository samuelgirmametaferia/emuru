/* head - first lines or bytes. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: head [-n N | -c N] [file...]\n")) return 0;
    long lines = 10, bytes = -1;
    int c, status = 0;
    for (int i = 1; i < argc; ++i) {          /* -5 shorthand */
        if (argv[i][0] == '-' && argv[i][1] >= '0' && argv[i][1] <= '9') { lines = atol(argv[i] + 1); argv[i] = (char *)"--"; }
    }
    while ((c = cu_getopt(argc, argv, "n:c:q")) != -1) {
        if (c == 'n') lines = atol(cu_optarg); else if (c == 'c') bytes = atol(cu_optarg); else if (c == 'q') continue; else return 2;
    }
    int files = argc - cu_optind;
    if (!files) argv[argc++] = (char *)"-";
    for (int i = cu_optind; i < argc; ++i) {
        if (!strcmp(argv[i], "--")) continue;
        FILE *f = cu_open_input(argv[i], "head");
        if (!f) { status = 1; continue; }
        if (files > 1) printf("%s==> %s <==\n", i > cu_optind ? "\n" : "", argv[i]);
        if (bytes >= 0) {
            int ch;
            for (long n = 0; n < bytes && (ch = fgetc(f)) != EOF; ++n) putchar(ch);
        } else {
            char *line = 0; size_t cap = 0; long n = 0;
            while (n < lines && cu_read_line(&line, &cap, f) > 0) { fputs(line, stdout); ++n; }
            free(line);
        }
        if (f != stdin) fclose(f);
    }
    return status;
}
