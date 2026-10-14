/* dirname - strip the last path component. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) { cu_error("dirname", "missing operand"); return 2; }
    for (int i = 1; i < argc; ++i) {
        char p[CU_PATH];
        emuru_strlcpy(p, argv[i], sizeof(p));
        size_t n = strlen(p);
        while (n > 1 && p[n - 1] == '/') p[--n] = 0;
        char *slash = strrchr(p, '/');
        if (!slash) puts(".");
        else if (slash == p) puts("/");
        else { *slash = 0; while (slash > p + 1 && slash[-1] == '/') *--slash = 0; puts(p); }
    }
    return 0;
}
