/* basename - strip directory (and optional suffix). */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) { cu_error("basename", "missing operand"); return 2; }
    char name[CU_PATH];
    emuru_strlcpy(name, cu_basename(argv[1]), sizeof(name));
    if (argc > 2) {
        size_t n = strlen(name), s = strlen(argv[2]);
        if (s < n && !strcmp(name + n - s, argv[2])) name[n - s] = 0;
    }
    puts(name);
    return 0;
}
