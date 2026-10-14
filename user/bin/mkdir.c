/* mkdir - create directories. */
#include "cu.h"
#include <string.h>

static const char usage[] = "usage: mkdir [-pv] directory...\n  -p  create parents, no error if existing\n";

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int parents = 0, verbose = 0, c, status = 0;
    while ((c = cu_getopt(argc, argv, "pv")) != -1) {
        if (c == 'p') parents = 1; else if (c == 'v') verbose = 1;
        else { fputs(usage, stderr); return 2; }
    }
    if (cu_optind == argc) { cu_error("mkdir", "missing operand"); return 2; }
    for (int i = cu_optind; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs))) { cu_error("mkdir", "%s: path too long", argv[i]); status = 1; continue; }
        if (parents) {
            for (char *p = abs + 1; ; ++p) {
                if (*p == '/' || !*p) {
                    char saved = *p;
                    *p = 0;
                    int kind = cu_stat(abs, 0);
                    if (kind == 2) { cu_error("mkdir", "'%s' exists and is a file", abs); status = 1; break; }
                    if (!kind) {
                        if (cu_mkdir(abs)) { cu_error("mkdir", "cannot create '%s'", abs); status = 1; break; }
                        if (verbose) printf("mkdir: created directory '%s'\n", abs);
                    }
                    *p = saved;
                    if (!saved) break;
                }
            }
            continue;
        }
        if (cu_stat(abs, 0)) { cu_error("mkdir", "cannot create '%s': exists", argv[i]); status = 1; continue; }
        if (cu_mkdir(abs)) { cu_error("mkdir", "cannot create '%s' (missing parent or no write capability)", argv[i]); status = 1; continue; }
        if (verbose) printf("mkdir: created directory '%s'\n", argv[i]);
    }
    return status;
}
