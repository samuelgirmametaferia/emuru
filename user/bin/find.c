/* find - search a namespace tree. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static const char usage[] = "usage: find [path...] [-name GLOB] [-iname GLOB] [-path GLOB] [-regex RE]\n"
    "            [-type f|d] [-maxdepth N] [-mindepth N] [-size [+-]N[kMG]] [-empty]\n";

static const char *name_glob, *iname_glob, *path_glob;
static cu_regex *regex;
static int type_filter, maxdepth = 1 << 30, mindepth, empty_only, size_cmp;
static uint64_t size_value;

static void lower(char *s) { for (; *s; ++s) if (*s >= 'A' && *s <= 'Z') *s += 32; }

static int matches(const char *abs, const char *name, int dir, uint64_t size) {
    if (type_filter == 'f' && dir) return 0;
    if (type_filter == 'd' && !dir) return 0;
    if (name_glob && !cu_glob_match(name_glob, name)) return 0;
    if (iname_glob) {
        char a[128], b[128];
        emuru_strlcpy(a, iname_glob, sizeof(a)); emuru_strlcpy(b, name, sizeof(b));
        lower(a); lower(b);
        if (!cu_glob_match(a, b)) return 0;
    }
    if (path_glob && !cu_glob_match(path_glob, abs)) return 0;
    if (regex && !cu_regexec(regex, abs, 0, 0)) return 0;
    if (size_cmp) {
        if (size_cmp == '+' && !(size > size_value)) return 0;
        if (size_cmp == '-' && !(size < size_value)) return 0;
        if (size_cmp == '=' && size != size_value) return 0;
    }
    if (empty_only) {
        if (dir) { cu_entry *l; int n = cu_list(abs, &l); if (n >= 0) free(l); if (n != 0) return 0; }
        else if (size) return 0;
    }
    return 1;
}

static void walk(const char *shown, const char *abs, int dir, uint64_t size, int depth) {
    if (depth >= mindepth && matches(abs, depth ? cu_basename(abs) : shown, dir, size)) puts(shown);
    if (!dir || depth >= maxdepth) return;
    cu_entry *list;
    int n = cu_list(abs, &list);
    if (n < 0) return;
    for (int i = 0; i < n; ++i) {
        char child[CU_PATH], child_shown[CU_PATH];
        cu_join(child, sizeof(child), abs, list[i].name);
        cu_join(child_shown, sizeof(child_shown), shown, list[i].name);
        walk(child_shown, child, list[i].dir, list[i].size, depth + 1);
    }
    free(list);
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int first_expr = 1;
    while (first_expr < argc && argv[first_expr][0] != '-') ++first_expr;
    for (int i = first_expr; i < argc; ++i) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(a, "-print")) continue;
        if (!strcmp(a, "-empty")) { empty_only = 1; continue; }
        if (!v) { cu_error("find", "missing argument to '%s'", a); return 2; }
        ++i;
        if (!strcmp(a, "-name")) name_glob = v;
        else if (!strcmp(a, "-iname")) iname_glob = v;
        else if (!strcmp(a, "-path") || !strcmp(a, "-wholename")) path_glob = v;
        else if (!strcmp(a, "-regex")) {
            const char *err;
            if (!(regex = cu_regcomp(v, 0, &err))) { cu_error("find", "bad regex: %s", err); return 2; }
        }
        else if (!strcmp(a, "-type")) type_filter = v[0];
        else if (!strcmp(a, "-maxdepth")) maxdepth = atoi(v);
        else if (!strcmp(a, "-mindepth")) mindepth = atoi(v);
        else if (!strcmp(a, "-size")) {
            int ok;
            size_cmp = v[0] == '+' || v[0] == '-' ? v[0] : '=';
            size_value = cu_parse_size(v + (size_cmp != '='), &ok);
            if (!ok) { cu_error("find", "bad size '%s'", v); return 2; }
        }
        else { cu_error("find", "unknown predicate '%s'", a); fputs(usage, stderr); return 2; }
    }
    if (first_expr == 1) { argv[0] = (char *)"."; first_expr = 1; walk(".", cu_cwd(), 1, 0, 0); return 0; }
    for (int i = 1; i < first_expr; ++i) {
        char abs[CU_PATH];
        uint64_t size = 0;
        int kind = cu_resolve(argv[i], abs, sizeof(abs)) ? 0 : cu_stat(abs, &size);
        if (!kind) { cu_error("find", "'%s': no such file or directory", argv[i]); continue; }
        walk(argv[i], abs, kind == 1, size, 0);
    }
    return 0;
}
