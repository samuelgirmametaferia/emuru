/* stat - describe an object. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: stat [--json] path...\n")) return 0;
    int json = 0, status = 0, first = 1;
    for (int i = 1; i < argc; ++i) if (!strcmp(argv[i], "--json")) json = 1;
    if (json) printf("[");
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--json")) continue;
        char abs[CU_PATH];
        uint64_t size = 0;
        int kind = cu_resolve(argv[i], abs, sizeof(abs)) ? 0 : cu_stat(abs, &size);
        if (!kind) { cu_error("stat", "cannot stat '%s'", argv[i]); status = 1; continue; }
        int sys = !strncmp(abs, "/system", 7);
        if (json) {
            printf("%s{\"path\": \"%s\", \"type\": \"%s\", \"size\": %llu, \"owner\": \"%s\", \"writable\": %s}",
                   first ? "" : ", ", abs, kind == 1 ? "directory" : "file", (unsigned long long)size,
                   sys ? "system" : "user", sys ? "false" : "true");
            first = 0;
            continue;
        }
        char human[24];
        cu_human(size, human, sizeof(human));
        printf("  Object: %s\n    Type: %s\n    Size: %llu bytes (%s)\n   Owner: %s\n  Access: %s\n",
               abs, kind == 1 ? "directory" : "file", (unsigned long long)size, human,
               sys ? "system package" : "user",
               sys ? "read-only (system objects reject ordinary write capabilities)" : "read/write with a filesystem write capability");
        printf("  Store:  ObjectFS v2 (checksummed, copy-on-write, journaled)\n");
    }
    if (json) printf("]\n");
    return status;
}
