/* The handful of file operations Night shift needs, over capabilities. Each
 * returns the kernel's answer unchanged, so a refusal is visible as one. */
#include "night.h"
#include <string.h>

long night_read(const char *path, char *out, size_t size) {
    emuru_file f;
    long r = emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f);
    out[0] = 0;
    if (r < 0) return r;
    size_t n = 0;
    while (n + 1 < size) {
        long got = emuru_file_read(f, n, out + n, size - 1 - n > 4096 ? 4096 : size - 1 - n);
        if (got <= 0) break;
        n += (size_t)got;
    }
    out[n] = 0;
    emuru_object_close(f.token);
    return (long)n;
}

long night_write(const char *path, const char *text, int append) {
    emuru_file f;
    emuru_entry entry;
    uint64_t at = 0;
    if (append && emuru_namespace_describe(emuru_root_namespace(), path, &entry) >= 0) at = entry.size;
    long r = emuru_namespace_open(emuru_root_namespace(), path,
                                  EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | (append ? 0 : EMURU_OPEN_TRUNCATE), &f);
    if (r < 0) return r;
    size_t length = strlen(text), done = 0;
    while (done < length) {
        r = emuru_file_write(f, at + done, text + done, length - done > 4096 ? 4096 : length - done);
        if (r <= 0) break;
        done += (size_t)r;
    }
    emuru_object_close(f.token);
    return r < 0 ? r : (long)done;
}

long night_delete(const char *path) { return emuru_namespace_delete(emuru_root_namespace(), path); }

long night_first(const char *dir, char *name, size_t size) {
    static emuru_entry entries[64];
    long n = emuru_namespace_list(emuru_root_namespace(), dir, entries, 64);
    if (n < 0) return n;
    const char *best = 0;
    for (long i = 0; i < n; ++i)
        if (!best || strcmp(entries[i].name, best) < 0) best = entries[i].name;
    if (!best || strlen(best) >= size) return 0;
    strcpy(name, best);
    return 1;
}

int night_field(const char *text, const char *key, char *out, size_t size) {
    size_t k = strlen(key);
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line) : strlen(line);
        if (n > k && !strncmp(line, key, k) && line[k] == ' ') {
            n -= k + 1;
            if (n >= size) n = size - 1;
            memcpy(out, line + k + 1, n);
            out[n] = 0;
            return 1;
        }
        line = end ? end + 1 : 0;
    }
    if (size) out[0] = 0;
    return 0;
}
