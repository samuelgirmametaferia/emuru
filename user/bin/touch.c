/* touch - create empty files. (ObjectFS keeps no timestamps.) */
#include "cu.h"

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: touch file...\n  creates each file if it does not exist\n")) return 0;
    int status = 0;
    if (argc < 2) { cu_error("touch", "missing file operand"); return 2; }
    for (int i = 1; i < argc; ++i) {
        if (argv[i][0] == '-') continue;
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs))) { status = 1; continue; }
        if (cu_stat(abs, 0)) continue;
        if (cu_write_file(abs, "", 0, 0)) { cu_error("touch", "cannot touch '%s'", argv[i]); status = 1; }
    }
    return status;
}
