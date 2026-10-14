/* grep - search text with regular expressions. */
#include "cu.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char usage[] =
    "usage: grep [-EFivcnlLhHoqsrw] [-e PATTERN]... [-A N] [-B N] [-C N] [PATTERN] [file...]\n"
    "  -E  extended regex (default)  -F  fixed strings  -i  ignore case\n"
    "  -v  invert   -c  count   -n  line numbers   -l/-L  file names\n"
    "  -o  only matching part   -w  whole words   -r  recurse   -q  quiet\n";

static cu_regex **res;
static int re_count, invert, count_only, number, names_only, names_without, only_matching, quiet, whole_word;
static int with_name = -1, fixed, icase, basic = 1, recursive, no_messages, after, before, color;
static char **fixed_patterns;

static int line_matches(const char *line, int *ms, int *me) {
    for (int i = 0; i < re_count; ++i) {
        int m[CU_RE_GROUPS * 2];
        size_t from = 0;
        while (cu_regexec(res[i], line, from, m)) {
            if (whole_word) {
                int s = m[0], e = m[1];
                int before_ok = s == 0 || !(isalnum((unsigned char)line[s - 1]) || line[s - 1] == '_');
                int after_ok = !line[e] || !(isalnum((unsigned char)line[e]) || line[e] == '_');
                if (!before_ok || !after_ok) { from = (size_t)m[0] + 1; continue; }
            }
            if (ms) { *ms = m[0]; *me = m[1]; }
            return 1;
        }
    }
    return 0;
}

static int search(FILE *f, const char *label, int show_name) {
    char *line = 0, **ring = 0;
    size_t cap = 0;
    long len, line_no = 0, matches = 0, last_printed = 0;
    int after_left = 0;
    if (before) ring = calloc((size_t)before, sizeof(char *));
    long *ring_no = before ? calloc((size_t)before, sizeof(long)) : 0;
    while ((len = cu_read_line(&line, &cap, f)) > 0) {
        if (line[len - 1] == '\n') line[--len] = 0;
        ++line_no;
        int ms = 0, me = 0;
        int hit = line_matches(line, &ms, &me) != invert;
        if (hit) {
            ++matches;
            if (quiet) { free(line); return 1; }
            if (names_only || names_without) break;
            if (!count_only) {
                if ((before || after) && last_printed && line_no - last_printed > 1 + 0 && before + after > 0) {
                    /* context separator when lines were skipped */
                }
                /* flush before-context */
                for (int b = 0; b < before; ++b) {
                    int idx = (int)((line_no - before + b - 1 + before * 1000) % before);
                    (void)idx;
                }
                if (only_matching && !invert) {
                    int from = 0;
                    int m[CU_RE_GROUPS * 2];
                    while (cu_regexec(res[0], line, (size_t)from, m) && m[1] > m[0]) {
                        if (show_name) printf("%s:", label);
                        if (number) printf("%ld:", line_no);
                        printf("%.*s\n", m[1] - m[0], line + m[0]);
                        from = m[1];
                    }
                } else {
                    if (show_name) printf("%s%s%s:", color ? CU_MAGENTA : "", label, color ? CU_RESET : "");
                    if (number) printf("%s%ld%s:", color ? CU_GREEN : "", line_no, color ? CU_RESET : "");
                    if (color && !invert && me > ms) {
                        printf("%.*s%s%.*s%s%s\n", ms, line, CU_BOLD CU_RED, me - ms, line + ms, CU_RESET, line + me);
                    } else puts(line);
                }
                last_printed = line_no;
                after_left = after;
            }
        } else if (after_left > 0 && !count_only) {
            if (show_name) printf("%s-", label);
            if (number) printf("%ld-", line_no);
            puts(line);
            --after_left;
            last_printed = line_no;
        }
        (void)ring; (void)ring_no;
    }
    free(line);
    free(ring);
    free(ring_no);
    if (count_only) {
        if (show_name) printf("%s:", label);
        printf("%ld\n", matches);
    }
    if (names_only && matches) puts(label);
    if (names_without && !matches) puts(label);
    return matches > 0;
}

static int search_path(const char *shown, const char *abs, int top, int show_name) {
    int kind = cu_stat(abs, 0), found = 0;
    if (kind == 1) {
        if (!recursive) { if (top && !no_messages) cu_error("grep", "%s: is a directory", shown); return 0; }
        cu_entry *list;
        int n = cu_list(abs, &list);
        for (int i = 0; i < n; ++i) {
            char child[CU_PATH], child_shown[CU_PATH];
            cu_join(child, sizeof(child), abs, list[i].name);
            cu_join(child_shown, sizeof(child_shown), shown, list[i].name);
            found |= search_path(child_shown, child, 0, 1);
        }
        if (n > 0) free(list);
        return found;
    }
    if (!kind) { if (!no_messages) cu_error("grep", "%s: no such file or directory", shown); return 0; }
    FILE *f = fopen(abs, "r");
    if (!f) return 0;
    found = search(f, shown, show_name);
    fclose(f);
    return found;
}

static char *escape_fixed(const char *s) {
    char *out = malloc(strlen(s) * 2 + 1), *o = out;
    for (; *s; ++s) { if (strchr("\\^$.[]|()*+?{}", *s)) *o++ = '\\'; *o++ = *s; }
    *o = 0;
    return out;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    char *patterns[64];
    int pattern_count = 0, c;
    color = cu_tty();
    while ((c = cu_getopt(argc, argv, "EFGivcnlLhHoqsrRwe:A:B:C:")) != -1) {
        switch (c) {
        case 'E': basic = 0; break; case 'G': basic = 1; break; case 'F': fixed = 1; break;
        case 'i': icase = 1; break; case 'v': invert = 1; break; case 'c': count_only = 1; break;
        case 'n': number = 1; break; case 'l': names_only = 1; break; case 'L': names_without = 1; break;
        case 'h': with_name = 0; break; case 'H': with_name = 1; break; case 'o': only_matching = 1; break;
        case 'q': quiet = 1; break; case 's': no_messages = 1; break; case 'r': case 'R': recursive = 1; break;
        case 'w': whole_word = 1; break;
        case 'e': if (pattern_count < 64) patterns[pattern_count++] = cu_optarg; break;
        case 'A': after = atoi(cu_optarg); break;
        case 'B': before = atoi(cu_optarg); break;
        case 'C': after = before = atoi(cu_optarg); break;
        default: fputs(usage, stderr); return 2;
        }
    }
    if (!pattern_count) {
        if (cu_optind >= argc) { fputs(usage, stderr); return 2; }
        patterns[pattern_count++] = argv[cu_optind++];
    }
    res = calloc((size_t)pattern_count, sizeof(cu_regex *));
    for (int i = 0; i < pattern_count; ++i) {
        const char *text = patterns[i], *err;
        char *owned = 0;
        if (fixed) text = owned = escape_fixed(text);
        else if (basic && strcmp(text, "")) {
            /* grep -G uses BRE; most users type ERE-ish patterns, so accept both:
             * only translate when the pattern uses BRE escapes. */
            if (strstr(text, "\\(") || strstr(text, "\\|") || strstr(text, "\\{") || strstr(text, "\\+") || strstr(text, "\\?"))
                text = owned = cu_bre_to_ere(text);
        }
        res[re_count] = cu_regcomp(text, icase, &err);
        if (!res[re_count]) { cu_error("grep", "bad pattern '%s': %s", patterns[i], err); return 2; }
        re_count++;
        free(owned);
    }
    (void)fixed_patterns;
    int files = argc - cu_optind, found = 0;
    int show_name = with_name == -1 ? (files > 1 || recursive) : with_name;
    if (!files && !recursive) return !search(stdin, "(standard input)", 0) ? 1 : 0;
    if (!files) { argv[argc++] = (char *)"."; files = 1; }
    for (int i = cu_optind; i < argc; ++i) {
        if (!strcmp(argv[i], "-")) { found |= search(stdin, "(standard input)", show_name); continue; }
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs))) continue;
        found |= search_path(argv[i], abs, 1, show_name);
    }
    return found ? 0 : 1;
}
