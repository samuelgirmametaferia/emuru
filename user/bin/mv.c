/* mv - move (copy then delete; ObjectFS has no rename operation yet). */
#include "cpmv.h"

static const char usage[] = "usage: mv [-vn] source... dest\n";

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int c, status = 0;
    while ((c = cu_getopt(argc, argv, "vnf")) != -1) {
        if (c == 'v') verbose = 1; else if (c == 'n') no_clobber = 1; else if (c == 'f') continue;
        else { fputs(usage, stderr); return 2; }
    }
    if (argc - cu_optind < 2) { cu_error("mv", "missing destination operand"); return 2; }
    char dest[CU_PATH];
    if (cu_resolve(argv[argc - 1], dest, sizeof(dest))) return 1;
    int dest_dir = cu_stat(dest, 0) == 1;
    if (argc - cu_optind > 2 && !dest_dir) { cu_error("mv", "target '%s' is not a directory", argv[argc - 1]); return 1; }
    for (int i = cu_optind; i < argc - 1; ++i) {
        char src[CU_PATH], to[CU_PATH];
        if (cu_resolve(argv[i], src, sizeof(src)) || !cu_stat(src, 0)) {
            cu_error("mv", "cannot stat '%s': no such file or directory", argv[i]); status = 1; continue;
        }
        target_path(src, dest, dest_dir, to, sizeof(to));
        if (!strcmp(src, to)) continue;
        if (copy_tree("mv", src, to)) { status = 1; continue; }
        if (remove_tree(src)) { cu_error("mv", "copied, but cannot remove '%s'", argv[i]); status = 1; }
    }
    return status;
}
