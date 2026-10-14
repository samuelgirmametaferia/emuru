/* Shared recursive copy for cp and mv (ObjectFS has no rename). */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

static int verbose, no_clobber;

static __attribute__((unused)) int copy_file(const char *tool, const char *src, const char *dst) {
    if (no_clobber && cu_stat(dst, 0)) return 0;
    size_t length = 0;
    char *data = cu_read_file(src, &length);
    if (!data) { cu_error(tool, "cannot read '%s'", src); return 1; }
    int r = cu_write_file(dst, data, length, 0);
    free(data);
    if (r) { cu_error(tool, "cannot write '%s' (no write capability or read-only system object)", dst); return 1; }
    if (verbose) printf("'%s' -> '%s'\n", src, dst);
    return 0;
}

static __attribute__((unused)) int copy_tree(const char *tool, const char *src, const char *dst) {
    int kind = cu_stat(src, 0);
    if (kind == 2) return copy_file(tool, src, dst);
    if (kind != 1) { cu_error(tool, "cannot stat '%s'", src); return 1; }
    if (!strncmp(dst, src, strlen(src)) && (dst[strlen(src)] == '/' || !dst[strlen(src)])) {
        cu_error(tool, "cannot copy '%s' into itself", src);
        return 1;
    }
    if (cu_stat(dst, 0) != 1 && cu_mkdir(dst)) { cu_error(tool, "cannot create directory '%s'", dst); return 1; }
    if (verbose) printf("'%s' -> '%s'\n", src, dst);
    cu_entry *list;
    int n = cu_list(src, &list), status = 0;
    if (n < 0) { cu_error(tool, "cannot list '%s'", src); return 1; }
    for (int i = 0; i < n; ++i) {
        char a[CU_PATH], b[CU_PATH];
        cu_join(a, sizeof(a), src, list[i].name);
        cu_join(b, sizeof(b), dst, list[i].name);
        status |= copy_tree(tool, a, b);
    }
    free(list);
    return status;
}

static __attribute__((unused)) int remove_tree(const char *abs) {
    if (cu_stat(abs, 0) == 1) {
        cu_entry *list;
        int n = cu_list(abs, &list);
        if (n < 0) return 1;
        for (int i = 0; i < n; ++i) {
            char child[CU_PATH];
            cu_join(child, sizeof(child), abs, list[i].name);
            if (remove_tree(child)) { free(list); return 1; }
        }
        free(list);
    }
    return cu_remove(abs);
}

/* Destination for SRC given the final operand: into a directory or onto a name. */
static __attribute__((unused)) int target_path(const char *src_abs, const char *dest_abs, int dest_is_dir, char *out, size_t size) {
    if (dest_is_dir) { cu_join(out, size, dest_abs, cu_basename(src_abs)); return 0; }
    emuru_strlcpy(out, dest_abs, size);
    return 0;
}
