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
    /* Edit script: ' ' keep, '-' remove (a), '+' add (b). */
    int cap = n + m + 1, k = 0, differ = 0;
    char *op = malloc((size_t)cap);
    int *ai = malloc(sizeof(int) * (size_t)cap), *bj = malloc(sizeof(int) * (size_t)cap);
    int i = 0, j = 0;
    while (i < n || j < m) {
        if (i < n && j < m && !strcmp(a[i], b[j])) { op[k] = ' '; ai[k] = i++; bj[k++] = j++; }
        else if (j < m && (i == n || L(i, j + 1) >= L(i + 1, j))) { op[k] = '+'; ai[k] = i; bj[k++] = j++; differ = 1; }
        else { op[k] = '-'; ai[k] = i++; bj[k++] = j; differ = 1; }
    }
    if (!differ) return 0;                    /* identical: say nothing */
    int color = cu_tty();
    const int context = 3;
    printf("--- %s\n+++ %s\n", argv[1], argv[2]);
    for (int s0 = 0; s0 < k;) {
        if (op[s0] == ' ') { ++s0; continue; }
        /* Hunk: from `context` lines before this change to `context` after
         * the last change that is within 2*context of the previous one. */
        int start = s0 - context < 0 ? 0 : s0 - context, end = s0;
        for (int t = s0; t < k; ++t) {
            if (op[t] != ' ') end = t;
            else if (t - end > 2 * context) break;
        }
        end = end + context >= k ? k - 1 : end + context;
        int na = 0, nb = 0;
        for (int t = start; t <= end; ++t) { if (op[t] != '+') ++na; if (op[t] != '-') ++nb; }
        printf("%s@@ -%d,%d +%d,%d @@%s\n", color ? CU_CYAN : "", ai[start] + 1, na, bj[start] + 1, nb, color ? CU_RESET : "");
        for (int t = start; t <= end; ++t) {
            if (op[t] == ' ') printf(" %s\n", a[ai[t]]);
            else if (op[t] == '-') printf("%s-%s%s\n", color ? CU_RED : "", a[ai[t]], color ? CU_RESET : "");
            else printf("%s+%s%s\n", color ? CU_GREEN : "", b[bj[t]], color ? CU_RESET : "");
        }
        s0 = end + 1;
    }
    return 1;
}
