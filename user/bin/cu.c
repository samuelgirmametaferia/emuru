/* Shared runtime for Emuru's command-line tools. See cu.h. */
#include "cu.h"
#include <ctype.h>
#include <emuru/bootstrap.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ---- options ---------------------------------------------------------------- */
char *cu_optarg;
int cu_optind = 1, cu_optopt;
static int optpos = 1;

int cu_getopt(int argc, char **argv, const char *spec) {
    cu_optarg = 0;
    if (cu_optind >= argc) return -1;
    char *arg = argv[cu_optind];
    if (optpos == 1) {
        if (arg[0] != '-' || !arg[1]) return -1;
        if (!strcmp(arg, "--")) { cu_optind++; return -1; }
        if (arg[1] == '-') return -1;              /* long options: caller's job */
    }
    int c = (unsigned char)arg[optpos];
    const char *hit = c == ':' ? 0 : strchr(spec, c);
    cu_optopt = c;
    if (!hit) {
        if (!arg[++optpos]) { cu_optind++; optpos = 1; }
        return '?';
    }
    if (hit[1] == ':') {
        if (arg[optpos + 1]) cu_optarg = arg + optpos + 1;
        else if (cu_optind + 1 < argc) cu_optarg = argv[++cu_optind];
        else { cu_optind++; optpos = 1; return ':'; }
        cu_optind++;
        optpos = 1;
        return c;
    }
    if (!arg[++optpos]) { cu_optind++; optpos = 1; }
    return c;
}

int cu_help(int argc, char **argv, const char *usage) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--")) break;
        if (!strcmp(argv[i], "--help")) { fputs(usage, stdout); return 1; }
    }
    return 0;
}

/* ---- paths ---------------------------------------------------------------- */
const char *cu_cwd(void) {
    const char *pwd = getenv("PWD");
    return pwd && pwd[0] == '/' ? pwd : "/home/system";
}

int cu_resolve(const char *path, char *out, size_t size) {
    char joined[CU_PATH * 2];
    if (!path || !*path) path = ".";
    if (path[0] == '~' && (path[1] == 0 || path[1] == '/')) {
        const char *home = getenv("HOME");
        snprintf(joined, sizeof(joined), "%s%s", home ? home : "/home/system", path + 1);
    } else if (path[0] == '/') {
        snprintf(joined, sizeof(joined), "%s", path);
    } else {
        snprintf(joined, sizeof(joined), "%s/%s", cu_cwd(), path);
    }
    /* Normalise into out: collapse '//', drop '.', pop on '..'. */
    size_t n = 0;
    if (size < 2) return -1;
    out[n++] = '/';
    const char *p = joined;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') ++p;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n > 1) {
                --n;
                while (n > 1 && out[n - 1] != '/') --n;
                if (n > 1) --n;
            }
            continue;
        }
        if (n > 1) { if (n + 1 >= size) return -1; out[n++] = '/'; }
        if (n + len >= size) return -1;
        memcpy(out + n, start, len);
        n += len;
    }
    out[n] = 0;
    return 0;
}

const char *cu_basename(const char *path) {
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') --n;
    size_t i = n;
    while (i && path[i - 1] != '/') --i;
    static char name[CU_PATH];
    size_t len = n - i;
    if (len >= sizeof(name)) len = sizeof(name) - 1;
    memcpy(name, path + i, len);
    name[len] = 0;
    if (!len && n) strcpy(name, "/");
    return name;
}

void cu_join(char *out, size_t size, const char *dir, const char *name) {
    size_t n = strlen(dir);
    if (n && dir[n - 1] == '/') snprintf(out, size, "%s%s", dir, name);
    else snprintf(out, size, "%s/%s", dir, name);
}

/* ---- filesystem ------------------------------------------------------------- */
int cu_stat(const char *abs, uint64_t *size) {
    emuru_namespace root = emuru_root_namespace();
    if (!strcmp(abs, "/")) { if (size) *size = 0; return 1; }
    emuru_entry entry;
    if (emuru_namespace_describe(root, abs, &entry) < 0) return 0;
    if (size) *size = entry.size;
    return entry.kind == EMURU_ENTRY_DIRECTORY ? 1 : 2;
}

static int entry_order(const void *a, const void *b) {
    return strcmp(((const cu_entry *)a)->name, ((const cu_entry *)b)->name);
}

int cu_list(const char *abs, cu_entry **out) {
    emuru_namespace root = emuru_root_namespace();
    int capacity = 64;
    for (;;) {
        emuru_entry *raw = malloc(sizeof(emuru_entry) * (size_t)capacity);
        if (!raw) return -1;
        long n = emuru_namespace_list(root, abs, raw, capacity);
        if (n < 0) { free(raw); return -1; }
        if (n >= capacity && capacity < 4096) { free(raw); capacity *= 4; continue; }
        cu_entry *list = malloc(sizeof(cu_entry) * (size_t)(n ? n : 1));
        if (!list) { free(raw); return -1; }
        for (long i = 0; i < n; ++i) {
            emuru_strlcpy(list[i].name, raw[i].name, sizeof(list[i].name));
            list[i].dir = raw[i].kind == EMURU_ENTRY_DIRECTORY;
            list[i].size = raw[i].size;
        }
        free(raw);
        qsort(list, (size_t)n, sizeof(cu_entry), entry_order);
        *out = list;
        return (int)n;
    }
}

long cu_last_error;

const char *cu_reason(void) {
    switch (cu_last_error) {
    case EMURU_EPERM: return "denied by an ark guard (see: ark check PATH, ark elevate)";
    case EMURU_EINVAL: return "missing parent, not empty, or invalid name";
    default: return "failed";
    }
}

int cu_mkdir(const char *abs) {
    cu_last_error = emuru_namespace_create_directory(emuru_root_namespace(), abs);
    return cu_last_error < 0 ? -1 : 0;
}

int cu_remove(const char *abs) {
    cu_last_error = emuru_namespace_delete(emuru_root_namespace(), abs);
    return cu_last_error < 0 ? -1 : 0;
}

char *cu_read_file(const char *abs, size_t *length) {
    emuru_namespace root = emuru_root_namespace();
    emuru_file file;
    if (emuru_namespace_open(root, abs, EMURU_OPEN_READ, &file) < 0) return 0;
    size_t capacity = 4096, used = 0;
    char *data = malloc(capacity + 1);
    for (;;) {
        if (!data) break;
        if (used == capacity) {
            capacity *= 2;
            char *grown = realloc(data, capacity + 1);
            if (!grown) { free(data); data = 0; break; }
            data = grown;
        }
        long r = emuru_file_read(file, used, data + used, capacity - used);
        if (r <= 0) break;
        used += (size_t)r;
    }
    emuru_object_close(file.token);
    if (!data) return 0;
    data[used] = 0;
    if (length) *length = used;
    return data;
}

int cu_write_file(const char *abs, const void *data, size_t length, int append) {
    emuru_namespace root = emuru_root_namespace();
    emuru_file file;
    unsigned flags = EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | (append ? 0 : EMURU_OPEN_TRUNCATE);
    if (emuru_namespace_open(root, abs, flags, &file) < 0) return -1;
    uint64_t offset = 0;
    if (append) { uint64_t size = 0; if (cu_stat(abs, &size) == 2) offset = size; }
    long r = length ? emuru_file_write(file, offset, data, length) : 0;
    emuru_object_close(file.token);
    return r < 0 || (size_t)r != length ? -1 : 0;
}

FILE *cu_open_input(const char *path, const char *tool) {
    if (!path || !strcmp(path, "-")) return stdin;
    char abs[CU_PATH];
    if (cu_resolve(path, abs, sizeof(abs))) { cu_error(tool, "%s: path too long", path); return 0; }
    int kind = cu_stat(abs, 0);
    if (kind == 1) { cu_error(tool, "%s: is a directory", path); return 0; }
    FILE *f = kind ? fopen(abs, "r") : 0;
    if (!f) cu_error(tool, "%s: no such file", path);
    return f;
}

/* ---- output --------------------------------------------------------------- */
int cu_tty(void) {
    const char *tty = getenv("EMURU_TTY");
    const char *color = getenv("NO_COLOR");
    return tty && tty[0] == '1' && !(color && *color);
}

int cu_columns(void) {
    const char *c = getenv("COLUMNS");
    int n = c ? atoi(c) : 0;
    return n > 10 ? n : 80;
}

int cu_lines(void) {
    const char *c = getenv("LINES");
    int n = c ? atoi(c) : 0;
    return n > 4 ? n : 24;
}

void cu_human(uint64_t bytes, char *out, size_t size) {
    static const char units[] = "BKMGTP";
    if (bytes < 1024) { snprintf(out, size, "%lluB", (unsigned long long)bytes); return; }
    double value = (double)bytes;
    int unit = 0;
    while (value >= 1024.0 && unit < 5) { value /= 1024.0; ++unit; }
    if (value < 10.0) snprintf(out, size, "%.1f%c", value, units[unit]);
    else snprintf(out, size, "%.0f%c", value, units[unit]);
}

void cu_error(const char *tool, const char *format, ...) {
    fflush(stdout);
    char line[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (cu_tty()) fprintf(stderr, "\033[31m%s:\033[0m %s\n", tool, line);
    else fprintf(stderr, "%s: %s\n", tool, line);
}

long cu_read_line(char **line, size_t *capacity, FILE *stream) {
    return emuru_read_line(line, capacity, stream);
}

/* ---- glob ------------------------------------------------------------------- */
static int class_match(const char **pattern, int c) {
    const char *p = *pattern + 1;
    int negate = *p == '!' || *p == '^';
    if (negate) ++p;
    int matched = 0;
    if (*p == ']') { matched |= c == ']'; ++p; }
    while (*p && *p != ']') {
        if (p[1] == '-' && p[2] && p[2] != ']') {
            if (c >= (unsigned char)p[0] && c <= (unsigned char)p[2]) matched = 1;
            p += 3;
        } else {
            if (c == (unsigned char)*p) matched = 1;
            ++p;
        }
    }
    if (*p != ']') return -1;
    *pattern = p;
    return matched != negate;
}

int cu_glob_match(const char *pattern, const char *text) {
    const char *star_p = 0, *star_t = 0;
    while (*text) {
        if (*pattern == '*') { star_p = ++pattern; star_t = text; continue; }
        if (*pattern == '?') { ++pattern; ++text; continue; }
        if (*pattern == '[') {
            const char *p = pattern;
            int m = class_match(&p, (unsigned char)*text);
            if (m > 0) { pattern = p + 1; ++text; continue; }
            if (m < 0 && *text == '[') { ++pattern; ++text; continue; }
        } else {
            if (*pattern == '\\' && pattern[1]) ++pattern;
            if (*pattern == *text) { ++pattern; ++text; continue; }
        }
        if (!star_p) return 0;
        pattern = star_p;
        text = ++star_t;
    }
    while (*pattern == '*') ++pattern;
    return !*pattern;
}

uint64_t cu_parse_size(const char *text, int *ok) {
    char *end;
    unsigned long long v = strtoull(text, &end, 10);
    *ok = end != text;
    switch (toupper((unsigned char)*end)) {
    case 'K': v <<= 10; ++end; break;
    case 'M': v <<= 20; ++end; break;
    case 'G': v <<= 30; ++end; break;
    default: break;
    }
    if (*end == 'B' || *end == 'b') ++end;
    if (*end) *ok = 0;
    return v;
}

/* ---- running commands ----------------------------------------------------------- */
int cu_which(const char *name, char *out, size_t size) {
    if (strchr(name, '/')) return !cu_resolve(name, out, size) && cu_stat(out, 0) == 2;
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/system/bin:/system/apps";
    while (*path) {
        size_t n = strcspn(path, ":");
        if (n && n < CU_PATH) {
            char dir[CU_PATH];
            memcpy(dir, path, n);
            dir[n] = 0;
            cu_join(out, size, dir, name);
            if (cu_stat(out, 0) == 2) return 1;
        }
        path += n;
        if (*path == ':') ++path;
    }
    return 0;
}

void cu_quote_append(char *out, size_t size, const char *word) {
    if (out[0]) emuru_strlcat(out, " ", size);
    emuru_strlcat(out, "'", size);
    for (const char *s = word; *s; ++s) {
        if (*s == '\'') emuru_strlcat(out, "'\\''", size);
        else { char ch[2] = { *s, 0 }; emuru_strlcat(out, ch, size); }
    }
    emuru_strlcat(out, "'", size);
}

int cu_run(const char *name, const char *args) {
    char path[CU_PATH];
    if (!cu_which(name, path, sizeof(path))) { cu_error(name, "command not found"); return 127; }
    const emuru_environment *env = emuru_env();
    unsigned grants = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LAUNCHER | EMURU_GRANT_ARK;
    if (!strncmp(path, "/system/apps/", 13)) {
        if (env->gpu) grants |= EMURU_GRANT_GPU;
        if (env->input) grants |= EMURU_GRANT_INPUT;
    }
    emuru_process child;
    if (emuru_process_spawn(path, args, grants, (emuru_pipe){ 0 }, &child) < 0) {
        cu_error(name, "cannot start");
        return 126;
    }
    char buffer[2048];
    for (;;) {
        long n = emuru_pipe_read(child.output, buffer, sizeof(buffer));
        if (n > 0) { fwrite(buffer, 1, (size_t)n, stdout); continue; }
        if (n == EMURU_EAGAIN) { fflush(stdout); emuru_sleep_us(1000); continue; }
        break;
    }
    fflush(stdout);
    long status = emuru_process_wait(child.pid);
    emuru_process_reap(child.pid);
    emuru_object_close(child.output.token);
    if (child.control) emuru_object_close(child.control);
    return status < 0 ? 126 : (int)(status & 0xff);
}
