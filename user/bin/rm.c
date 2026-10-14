/* rm - remove files and directory trees. */
#include "cpmv.h"

static const char usage[] = "usage: rm [-rfv] path...\n"
    "  -r  remove directories and their contents\n  -f  ignore missing paths\n  -v  explain\n";

static int force, rverbose;

static int remove_path(const char *shown, const char *abs, int recursive) {
    int kind = cu_stat(abs, 0);
    if (!kind) { if (force) return 0; cu_error("rm", "cannot remove '%s': no such file or directory", shown); return 1; }
    if (!strcmp(abs, "/") || !strcmp(abs, "/system") || !strncmp(abs, "/system/", 8)) {
        cu_error("rm", "refusing to remove '%s': system objects are owned by the package, not by you", shown);
        return 1;
    }
    if (kind == 1 && !recursive) { cu_error("rm", "cannot remove '%s': is a directory (use -r)", shown); return 1; }
    if (kind == 1 ? remove_tree(abs) : cu_remove(abs)) {
        cu_error("rm", "cannot remove '%s' (no write capability?)", shown);
        return 1;
    }
    if (rverbose) printf("removed '%s'\n", shown);
    return 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int recursive = 0, c, status = 0;
    while ((c = cu_getopt(argc, argv, "rRfvi")) != -1) {
        if (c == 'r' || c == 'R') recursive = 1; else if (c == 'f') force = 1;
        else if (c == 'v') rverbose = 1; else if (c == 'i') continue;
        else { fputs(usage, stderr); return 2; }
    }
    if (cu_optind == argc && !force) { cu_error("rm", "missing operand"); return 2; }
    for (int i = cu_optind; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs))) { status = 1; continue; }
        status |= remove_path(argv[i], abs, recursive);
    }
    return status;
}
