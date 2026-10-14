/* ls - list ObjectFS namespace entries. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static const char usage[] =
    "usage: ls [-aAlh1RrSdFC] [--json] [path...]\n"
    "  -a  include . and ..        -A  include hidden entries\n"
    "  -l  long listing            -h  human-readable sizes\n"
    "  -1  one entry per line      -C  columns (default on a terminal)\n"
    "  -R  recurse                 -r  reverse order\n"
    "  -S  sort by size            -d  list directories themselves\n"
    "  -F  append / to directories --json  machine-readable output\n";

static int all, almost_all, longform, human, one, recursive, reverse_order, by_size, dirs_only, classify, json, columns;
static int color;
static int first_json = 1;
static int status;

static int is_hidden(const char *name) { return name[0] == '.'; }

static const char *owner_of(const char *abs) {
    return !strncmp(abs, "/system", 7) && (abs[7] == 0 || abs[7] == '/') ? "system" : "user";
}

static int is_executable(const char *abs) {
    return !strncmp(abs, "/system/bin/", 12) || !strcmp(abs, "/system/init") || !strcmp(abs, "/system/console");
}

static void put_name(const cu_entry *e, const char *abs) {
    const char *start = "", *end = "";
    if (color) {
        if (e->dir) { start = CU_BOLD CU_BLUE; end = CU_RESET; }
        else if (is_executable(abs)) { start = CU_BOLD CU_GREEN; end = CU_RESET; }
        else if (is_hidden(e->name)) { start = CU_DIM; end = CU_RESET; }
    }
    printf("%s%s%s%s", start, e->name, end, classify && e->dir ? "/" : "");
}

static int sort_reverse;
static int compare(const void *a, const void *b) {
    const cu_entry *x = a, *y = b;
    int r;
    if (by_size && x->size != y->size) r = x->size < y->size ? 1 : -1;
    else r = strcmp(x->name, y->name);
    return sort_reverse ? -r : r;
}

static void json_string(const char *s) {
    putchar('"');
    for (; *s; ++s) {
        if (*s == '"' || *s == '\\') { putchar('\\'); putchar(*s); }
        else if ((unsigned char)*s < 32) printf("\\u%04x", *s);
        else putchar(*s);
    }
    putchar('"');
}

static void emit_json(const char *dir, const cu_entry *e, const char *abs) {
    printf("%s\n  {\"path\": ", first_json ? "" : ",");
    first_json = 0;
    json_string(abs);
    printf(", \"name\": ");
    json_string(e->name);
    printf(", \"type\": \"%s\", \"size\": %llu, \"owner\": \"%s\", \"parent\": ",
           e->dir ? "directory" : "file", (unsigned long long)e->size, owner_of(abs));
    json_string(dir);
    putchar('}');
}

static void print_entries(const char *dir, cu_entry *list, int n) {
    /* Filter. */
    int kept = 0;
    for (int i = 0; i < n; ++i) {
        if (is_hidden(list[i].name) && !all && !almost_all) continue;
        list[kept++] = list[i];
    }
    n = kept;
    sort_reverse = reverse_order;
    qsort(list, (size_t)n, sizeof(cu_entry), compare);
    char abs[CU_PATH];
    if (json) {
        for (int i = 0; i < n; ++i) { cu_join(abs, sizeof(abs), dir, list[i].name); emit_json(dir, &list[i], abs); }
        return;
    }
    if (longform) {
        int width = 1;
        for (int i = 0; i < n; ++i) {
            char size[24];
            if (human) cu_human(list[i].size, size, sizeof(size));
            else snprintf(size, sizeof(size), "%llu", (unsigned long long)list[i].size);
            int w = (int)strlen(size);
            if (w > width) width = w;
        }
        for (int i = 0; i < n; ++i) {
            cu_join(abs, sizeof(abs), dir, list[i].name);
            char size[24];
            if (list[i].dir) strcpy(size, "-");
            else if (human) cu_human(list[i].size, size, sizeof(size));
            else snprintf(size, sizeof(size), "%llu", (unsigned long long)list[i].size);
            const char *owner = owner_of(abs);
            if (color) printf("%s%c%s %s%-6s%s %*s  ", list[i].dir ? CU_BLUE : CU_DIM, list[i].dir ? 'd' : '-', CU_RESET,
                              CU_DIM, owner, CU_RESET, width, size);
            else printf("%c %-6s %*s  ", list[i].dir ? 'd' : '-', owner, width, size);
            put_name(&list[i], abs);
            putchar('\n');
        }
        return;
    }
    if (one || !columns) {
        for (int i = 0; i < n; ++i) { cu_join(abs, sizeof(abs), dir, list[i].name); put_name(&list[i], abs); putchar('\n'); }
        return;
    }
    /* Column layout: as many columns as fit, filled top to bottom. */
    int widest = 1;
    for (int i = 0; i < n; ++i) {
        int w = (int)strlen(list[i].name) + (classify && list[i].dir);
        if (w > widest) widest = w;
    }
    int cell = widest + 2, cols = cu_columns() / cell;
    if (cols < 1) cols = 1;
    int rows = (n + cols - 1) / cols;
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            int i = c * rows + r;
            if (i >= n) break;
            cu_join(abs, sizeof(abs), dir, list[i].name);
            put_name(&list[i], abs);
            int w = (int)strlen(list[i].name) + (classify && list[i].dir);
            if (c + 1 < cols && (c + 1) * rows + r < n) for (; w < cell; ++w) putchar(' ');
        }
        putchar('\n');
    }
}

static void list_dir(const char *shown, const char *abs, int header) {
    cu_entry *list;
    int n = cu_list(abs, &list);
    if (n < 0) { cu_error("ls", "cannot open directory '%s'", shown); status = 2; return; }
    if (header && !json) printf("%s%s:%s\n", color ? CU_BOLD : "", shown, color ? CU_RESET : "");
    if (all) {
        cu_entry *grown = realloc(list, sizeof(cu_entry) * (size_t)(n + 2));
        if (grown) {
            list = grown;
            memmove(list + 2, list, sizeof(cu_entry) * (size_t)n);
            list[0] = (cu_entry){ ".", 1, 0 };
            list[1] = (cu_entry){ "..", 1, 0 };
            n += 2;
        }
    }
    print_entries(abs, list, n);
    if (recursive) {
        for (int i = 0; i < n; ++i) {
            if (!list[i].dir || (is_hidden(list[i].name) && !all && !almost_all)) continue;
            if (!strcmp(list[i].name, ".") || !strcmp(list[i].name, "..")) continue;
            char child[CU_PATH], child_shown[CU_PATH];
            cu_join(child, sizeof(child), abs, list[i].name);
            cu_join(child_shown, sizeof(child_shown), shown, list[i].name);
            if (!json) putchar('\n');
            list_dir(child_shown, child, 1);
        }
    }
    free(list);
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--json")) { json = 1; for (int j = i; j < argc; ++j) argv[j] = argv[j + 1]; --argc; --i; }
    int c;
    while ((c = cu_getopt(argc, argv, "aAlh1RrSdFC")) != -1) {
        switch (c) {
        case 'a': all = 1; break;
        case 'A': almost_all = 1; break;
        case 'l': longform = 1; break;
        case 'h': human = 1; break;
        case '1': one = 1; break;
        case 'R': recursive = 1; break;
        case 'r': reverse_order = 1; break;
        case 'S': by_size = 1; break;
        case 'd': dirs_only = 1; break;
        case 'F': classify = 1; break;
        case 'C': columns = 2; break;
        default: cu_error("ls", "invalid option -- '%c'", cu_optopt); fputs(usage, stderr); return 2;
        }
    }
    color = cu_tty();
    if (columns != 2) columns = cu_tty();
    if (json) printf("[");
    int paths = argc - cu_optind;
    if (!paths) { argv[argc] = (char *)"."; argc++; paths = 1; }
    /* Files first (like GNU ls), then directories with headers. */
    cu_entry files[64];
    int file_count = 0;
    for (int i = cu_optind; i < argc; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs))) { cu_error("ls", "%s: path too long", argv[i]); status = 2; continue; }
        uint64_t size = 0;
        int kind = cu_stat(abs, &size);
        if (!kind) { cu_error("ls", "cannot access '%s': no such file or directory", argv[i]); status = 2; continue; }
        if (kind == 2 || dirs_only) {
            if (file_count < 64) {
                emuru_strlcpy(files[file_count].name, argv[i], sizeof(files[0].name));
                files[file_count].dir = kind == 1;
                files[file_count].size = size;
                file_count++;
            }
        }
    }
    if (file_count) {
        int saved_hidden = all;
        all = 1;
        print_entries(cu_cwd(), files, file_count);
        all = saved_hidden;
    }
    int shown_dirs = 0;
    for (int i = cu_optind; i < argc && !dirs_only; ++i) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs)) || cu_stat(abs, 0) != 1) continue;
        if (shown_dirs++ || file_count) { if (!json) putchar('\n'); }
        list_dir(argv[i], abs, paths > 1 || recursive);
    }
    if (json) printf("\n]\n");
    return status;
}
