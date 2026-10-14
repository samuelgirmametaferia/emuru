/* diff - line differences between two files (unified-style, LCS based). */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static char **split(char *text, int *count) {
    int cap = 64, n = 0;
    char **lines = malloc(sizeof(char *) * (size_t)cap);
    char *p = text;
    while (*p) {
        if (n == cap) { cap *= 2; lines = realloc(lines, sizeof(char *) * (size_t)cap); }
        lines[n++] = p;
        char *nl = strchr(p, '\n');
        if (!nl) break;
        *nl = 0;
        p = nl + 1;
    }
    *count = n;
    return lines;
}

int main(int argc, char **argv) {
    if (argc < 3 || cu_help(argc, argv, "usage: diff FILE1 FILE2\n")) { if (argc < 3) cu_error("diff", "missing operand"); return 2; }
    char *t[2];
    char abs[CU_PATH];
    for (int i = 0; i < 2; ++i) {
        if (cu_resolve(argv[i + 1], abs, sizeof(abs)) || !(t[i] = cu_read_file(abs, 0))) { cu_error("diff", "%s: cannot read", argv[i + 1]); return 2; }
    }
    int n, m;
    char **a = split(t[0], &n), **b = split(t[1], &m);
    if ((long)n * m > 4000000L) { cu_error("diff", "files too large"); return 2; }
    unsigned short *lcs = calloc((size_t)(n + 1) * (size_t)(m + 1), sizeof(unsigned short));
    if (!lcs) return 2;
    #define L(i, j) lcs[(size_t)(i) * (size_t)(m + 1) + (size_t)(j)]
    for (int i = n - 1; i >= 0; --i)
        for (int j = m - 1; j >= 0; --j)
            L(i, j) = !strcmp(a[i], b[j]) ? (unsigned short)(L(i + 1, j + 1) + 1) : (L(i + 1, j) > L(i, j + 1) ? L(i + 1, j) : L(i, j + 1));
    int color = cu_tty(), differ = 0;
    printf("--- %s\n+++ %s\n", argv[1], argv[2]);
    int i = 0, j = 0;
    while (i < n || j < m) {
        if (i < n && j < m && !strcmp(a[i], b[j])) { printf(" %s\n", a[i]); ++i; ++j; }
        else if (j < m && (i == n || L(i, j + 1) >= L(i + 1, j))) { printf("%s+%s%s\n", color ? CU_GREEN : "", b[j++], color ? CU_RESET : ""); differ = 1; }
        else { printf("%s-%s%s\n", color ? CU_RED : "", a[i++], color ? CU_RESET : ""); differ = 1; }
    }
    return differ;
}
