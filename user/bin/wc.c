/* wc - count lines, words, bytes. */
#include "cu.h"
#include <ctype.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: wc [-lwcm] [file...]\n")) return 0;
    int want_l = 0, want_w = 0, want_c = 0, c, status = 0;
    while ((c = cu_getopt(argc, argv, "lwcm")) != -1) {
        if (c == 'l') want_l = 1; else if (c == 'w') want_w = 1; else if (c == 'c' || c == 'm') want_c = 1; else return 2;
    }
    if (!want_l && !want_w && !want_c) want_l = want_w = want_c = 1;
    int files = argc - cu_optind;
    if (!files) argv[argc++] = (char *)"-";
    unsigned long long tl = 0, tw = 0, tc = 0;
    for (int i = cu_optind; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "wc");
        if (!f) { status = 1; continue; }
        unsigned long long l = 0, w = 0, b = 0;
        int in_word = 0, ch;
        while ((ch = fgetc(f)) != EOF) {
            ++b;
            if (ch == '\n') ++l;
            if (isspace(ch)) in_word = 0; else if (!in_word) { in_word = 1; ++w; }
        }
        if (f != stdin) fclose(f);
        if (want_l) printf("%7llu", l);
        if (want_w) printf("%7llu", w);
        if (want_c) printf("%7llu", b);
        if (files) printf(" %s", argv[i]);
        putchar('\n');
        tl += l; tw += w; tc += b;
    }
    if (files > 1) {
        if (want_l) printf("%7llu", tl);
        if (want_w) printf("%7llu", tw);
        if (want_c) printf("%7llu", tc);
        printf(" total\n");
    }
    return status;
}
