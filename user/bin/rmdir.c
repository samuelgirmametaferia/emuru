/* rmdir - remove empty directories. */
#include "cu.h"
#include <stdlib.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: rmdir directory...\n")) return 0;
    int status = 0;
    if (argc < 2) { cu_error("rmdir", "missing operand"); return 2; }
    for (int i = 1; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs)) || cu_stat(abs, 0) != 1) {
            cu_error("rmdir", "'%s': not a directory", argv[i]); status = 1; continue;
        }
        cu_entry *list;
        int n = cu_list(abs, &list);
        if (n > 0) { cu_error("rmdir", "'%s': directory not empty", argv[i]); status = 1; free(list); continue; }
        if (n == 0) free(list);
        if (cu_remove(abs)) { cu_error("rmdir", "cannot remove '%s'", argv[i]); status = 1; }
    }
    return status;
}
