/* tee - copy stdin to stdout and files. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    int append = 0, c;
    while ((c = cu_getopt(argc, argv, "a")) != -1) { if (c == 'a') append = 1; else return 2; }
    FILE *out[16];
    int n = 0;
    for (int i = cu_optind; i < argc && n < 16; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs)) || !(out[n] = fopen(abs, append ? "a" : "w"))) { cu_error("tee", "cannot open '%s'", argv[i]); continue; }
        ++n;
    }
    char buffer[2048];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), stdin)) > 0) {
        fwrite(buffer, 1, got, stdout);
        for (int i = 0; i < n; ++i) fwrite(buffer, 1, got, out[i]);
    }
    for (int i = 0; i < n; ++i) fclose(out[i]);
    return 0;
}
