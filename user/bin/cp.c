/* cp - copy files and directory trees. */
#include "cpmv.h"

static const char usage[] = "usage: cp [-rRvn] source... dest\n"
    "  -r, -R  copy directories recursively\n  -v  explain   -n  never overwrite\n";

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int recursive = 0, c, status = 0;
    while ((c = cu_getopt(argc, argv, "rRvnf")) != -1) {
        if (c == 'r' || c == 'R') recursive = 1; else if (c == 'v') verbose = 1;
        else if (c == 'n') no_clobber = 1; else if (c == 'f') continue;
        else { fputs(usage, stderr); return 2; }
    }
    if (argc - cu_optind < 2) { cu_error("cp", "missing destination operand"); fputs(usage, stderr); return 2; }
    char dest[CU_PATH];
    if (cu_resolve(argv[argc - 1], dest, sizeof(dest))) { cu_error("cp", "path too long"); return 1; }
    int dest_dir = cu_stat(dest, 0) == 1;
    if (argc - cu_optind > 2 && !dest_dir) { cu_error("cp", "target '%s' is not a directory", argv[argc - 1]); return 1; }
    for (int i = cu_optind; i < argc - 1; ++i) {
        char src[CU_PATH], to[CU_PATH];
        if (cu_resolve(argv[i], src, sizeof(src))) { status = 1; continue; }
        int kind = cu_stat(src, 0);
        if (!kind) { cu_error("cp", "cannot stat '%s': no such file or directory", argv[i]); status = 1; continue; }
        if (kind == 1 && !recursive) { cu_error("cp", "-r not specified; omitting directory '%s'", argv[i]); status = 1; continue; }
        target_path(src, dest, dest_dir, to, sizeof(to));
        status |= copy_tree("cp", src, to);
    }
    return status;
}
