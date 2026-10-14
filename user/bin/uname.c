/* uname - system identification. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: uname [-asnrvm]\n")) return 0;
    int all = argc == 1 ? 0 : 0, s = argc == 1, n = 0, r = 0, v = 0, m = 0;
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (a[0] != '-') continue;
        for (++a; *a; ++a) {
            if (*a == 'a') all = 1;
            else if (*a == 's') s = 1;
            else if (*a == 'n') n = 1;
            else if (*a == 'r') r = 1;
            else if (*a == 'v') v = 1;
            else if (*a == 'm') m = 1;
        }
    }
    if (all) s = n = r = v = m = 1;
    const char *parts[5]; int c = 0;
    if (s) parts[c++] = "Emuru";
    if (n) parts[c++] = "emuru";
    if (r) parts[c++] = "0.9";
    if (v) parts[c++] = "ObjectFS-v2 ark-1";
    if (m) parts[c++] = "x86_64";
    for (int i = 0; i < c; ++i) printf("%s%s", i ? " " : "", parts[i]);
    putchar('\n');
    return 0;
}
