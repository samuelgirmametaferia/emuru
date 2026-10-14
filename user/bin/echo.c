/* echo - print arguments. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    int newline = 1, escapes = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        const char *f = argv[i] + 1;
        int ok = 1;
        for (; *f; ++f) if (!strchr("neE", *f)) ok = 0;
        if (!ok) break;
        for (f = argv[i] + 1; *f; ++f) { if (*f == 'n') newline = 0; else if (*f == 'e') escapes = 1; else escapes = 0; }
    }
    for (int first = 1; i < argc; ++i, first = 0) {
        if (!first) putchar(' ');
        for (const char *p = argv[i]; *p; ++p) {
            if (escapes && *p == '\\' && p[1]) {
                ++p;
                switch (*p) {
                case 'n': putchar('\n'); break; case 't': putchar('\t'); break; case 'r': putchar('\r'); break;
                case 'e': putchar(27); break; case '\\': putchar('\\'); break; case '0': putchar(0); break;
                case 'c': return 0;
                default: putchar('\\'); putchar(*p);
                }
            } else putchar(*p);
        }
    }
    if (newline) putchar('\n');
    return 0;
}
