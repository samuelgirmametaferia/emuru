/* tail - last lines or bytes. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: tail [-n N | -c N] [file...]\n")) return 0;
    long lines = 10, bytes = -1;
    int c, status = 0;
    for (int i = 1; i < argc; ++i)
        if (argv[i][0] == '-' && argv[i][1] >= '0' && argv[i][1] <= '9') { lines = atol(argv[i] + 1); argv[i] = (char *)"--"; }
    while ((c = cu_getopt(argc, argv, "n:c:qf")) != -1) {
        if (c == 'n') lines = atol(cu_optarg); else if (c == 'c') bytes = atol(cu_optarg); else if (c == 'q' || c == 'f') continue; else return 2;
    }
    int files = argc - cu_optind;
    if (!files) argv[argc++] = (char *)"-";
    for (int i = cu_optind; i < argc; ++i) {
        if (!strcmp(argv[i], "--")) continue;
        FILE *f = cu_open_input(argv[i], "tail");
        if (!f) { status = 1; continue; }
        if (files > 1) printf("%s==> %s <==\n", i > cu_optind ? "\n" : "", argv[i]);
        size_t cap = 4096, used = 0;
        char *data = malloc(cap);
        size_t n;
        while ((n = fread(data + used, 1, cap - used, f)) > 0) {
            used += n;
            if (used == cap) { cap *= 2; data = realloc(data, cap); }
        }
        if (bytes >= 0) {
            size_t start = used > (size_t)bytes ? used - (size_t)bytes : 0;
            fwrite(data + start, 1, used - start, stdout);
        } else {
            size_t start = used;
            long seen = 0;
            if (used && data[used - 1] == '\n') --start;
            while (start > 0 && seen < lines) {
                while (start > 0 && data[start - 1] != '\n') --start;
                ++seen;
                if (seen < lines && start > 0) --start;
            }
            fwrite(data + start, 1, used - start, stdout);
        }
        free(data);
        if (f != stdin) fclose(f);
    }
    return status;
}
