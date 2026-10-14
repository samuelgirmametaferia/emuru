/* printf - formatted output. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static void escape(const char **p) {
    switch (**p) {
    case 'n': putchar('\n'); break; case 't': putchar('\t'); break; case 'r': putchar('\r'); break;
    case 'e': putchar(27); break; case '\\': putchar('\\'); break; case 'a': putchar(7); break;
    case '0': putchar(0); break; default: putchar('\\'); putchar(**p);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) { cu_error("printf", "missing format"); return 2; }
    const char *fmt = argv[1];
    int arg = 2;
    do {
        int used = 0;
        for (const char *p = fmt; *p; ++p) {
            if (*p == '\\' && p[1]) { ++p; escape(&p); continue; }
            if (*p != '%') { putchar(*p); continue; }
            if (p[1] == '%') { putchar('%'); ++p; continue; }
            char spec[32];
            size_t n = 0;
            spec[n++] = *p++;
            while (*p && strchr("-+ #0123456789.", *p) && n < 24) spec[n++] = *p++;
            char conv = *p;
            const char *value = arg < argc ? argv[arg++] : "";
            if (arg <= argc) used = 1;
            spec[n] = 0;
            char out[512];
            if (conv == 's') { strcat(spec, "s"); snprintf(out, sizeof(out), spec, value); fputs(out, stdout); }
            else if (conv == 'd' || conv == 'i') { strcat(spec, "lld"); snprintf(out, sizeof(out), spec, strtoll(value, 0, 0)); fputs(out, stdout); }
            else if (conv == 'u') { strcat(spec, "llu"); snprintf(out, sizeof(out), spec, strtoull(value, 0, 0)); fputs(out, stdout); }
            else if (conv == 'x' || conv == 'X' || conv == 'o') { char c[3] = { 'l', 'l', 0 }; strcat(spec, c); n = strlen(spec); spec[n] = conv; spec[n + 1] = 0; snprintf(out, sizeof(out), spec, strtoull(value, 0, 0)); fputs(out, stdout); }
            else if (conv == 'f' || conv == 'g' || conv == 'e') { n = strlen(spec); spec[n] = conv; spec[n + 1] = 0; snprintf(out, sizeof(out), spec, strtod(value, 0)); fputs(out, stdout); }
            else if (conv == 'c') putchar(value[0]);
            else if (conv == 'b') { for (const char *q = value; *q; ++q) { if (*q == '\\' && q[1]) { ++q; escape(&q); } else putchar(*q); } }
        }
        if (!used) break;
    } while (arg < argc);
    return 0;
}
