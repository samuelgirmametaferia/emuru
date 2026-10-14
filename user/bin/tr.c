/* tr - translate or delete characters. */
#include "cu.h"
#include <ctype.h>
#include <string.h>

static int expand(const char *spec, unsigned char *out, int max) {
    int n = 0;
    for (const char *p = spec; *p && n < max; ++p) {
        int ch = (unsigned char)*p;
        if (ch == '\\' && p[1]) {
            ++p;
            ch = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'r' ? '\r' : (unsigned char)*p;
        } else if (ch == '[' && p[1] == ':') {
            const char *e = strstr(p, ":]");
            if (e) {
                char name[16];
                size_t len = (size_t)(e - (p + 2));
                if (len < sizeof(name)) {
                    memcpy(name, p + 2, len); name[len] = 0;
                    for (int k = 0; k < 256 && n < max; ++k) {
                        int in = !strcmp(name, "alpha") ? isalpha(k) : !strcmp(name, "digit") ? isdigit(k) :
                                 !strcmp(name, "alnum") ? isalnum(k) : !strcmp(name, "upper") ? isupper(k) :
                                 !strcmp(name, "lower") ? islower(k) : !strcmp(name, "space") ? isspace(k) :
                                 !strcmp(name, "punct") ? ispunct(k) : 0;
                        if (in) out[n++] = (unsigned char)k;
                    }
                    p = e + 1;
                    continue;
                }
            }
        }
        if (p[1] == '-' && p[2]) {
            int hi = (unsigned char)p[2];
            for (int k = ch; k <= hi && n < max; ++k) out[n++] = (unsigned char)k;
            p += 2;
        } else out[n++] = (unsigned char)ch;
    }
    return n;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: tr [-dsc] SET1 [SET2]\n")) return 0;
    int del = 0, squeeze = 0, complement = 0, c;
    while ((c = cu_getopt(argc, argv, "dsc")) != -1) {
        if (c == 'd') del = 1; else if (c == 's') squeeze = 1; else if (c == 'c') complement = 1; else return 2;
    }
    if (cu_optind >= argc) { cu_error("tr", "missing operand"); return 2; }
    unsigned char set1[1024], set2[1024], map[256];
    int n1 = expand(argv[cu_optind], set1, 1024), n2 = cu_optind + 1 < argc ? expand(argv[cu_optind + 1], set2, 1024) : 0;
    int in1[256] = { 0 };
    for (int i = 0; i < n1; ++i) in1[set1[i]] = 1;
    if (complement) for (int i = 0; i < 256; ++i) in1[i] = !in1[i];
    for (int i = 0; i < 256; ++i) map[i] = (unsigned char)i;
    if (!del && n2) {
        if (complement) { for (int i = 0; i < 256; ++i) if (in1[i]) map[i] = set2[n2 - 1]; }
        else for (int i = 0; i < n1; ++i) map[set1[i]] = set2[i < n2 ? i : n2 - 1];
    }
    int ch, last = -1;
    while ((ch = getchar()) != EOF) {
        if (del && in1[ch]) continue;
        int out = map[ch];
        if (squeeze && out == last && (n2 ? in1[ch] : in1[ch])) continue;
        putchar(out);
        last = out;
    }
    return 0;
}
