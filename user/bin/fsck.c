/* fsck - verify the object filesystem.
 *
 * Reads every file's blocks, decrypts them and checks each block against its
 * stored CRC32C, and looks for objects whose parent directory is gone. The
 * pass is read-only and runs online. Policy fs.check: the owner's session. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>

static const char usage[] = "usage: fsck [--json]\n  verify every block of the object filesystem (read-only, online)\n";

static const char *field(const char *text, const char *key, char *out, size_t n) {
    size_t k = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        if (!strncmp(p, key, k) && p[k] == '=') {
            size_t len = strcspn(p + k + 1, "\n");
            if (len >= n) len = n - 1;
            memcpy(out, p + k + 1, len);
            out[len] = 0;
            return out;
        }
    }
    out[0] = 0;
    return out;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int json = argc > 1 && !strcmp(argv[1], "--json");
    if (!emuru_env()->ark) { cu_error("fsck", "no ark capability: run from a shell"); return 126; }
    static char reply[8000];
    uint64_t start = emuru_time_us();
    long r = emuru_ark_simple(ARK_FS_CHECK, 0, 0, 0, reply, sizeof(reply));
    if (r < 0) { cu_error("fsck", "%s", reply); return 1; }
    char v[8][32];
    const char *keys[8] = { "objects", "files", "directories", "blocks_verified", "extents", "fragmented_files", "corrupt", "orphans" };
    for (int i = 0; i < 8; ++i) field(reply, keys[i], v[i], sizeof(v[i]));
    unsigned long ms = (unsigned long)((emuru_time_us() - start) / 1000);
    if (json) {
        printf("{");
        for (int i = 0; i < 8; ++i) printf("%s\"%s\": %s", i ? ", " : "", keys[i], v[i][0] ? v[i] : "0");
        printf(", \"milliseconds\": %lu}\n", ms);
        return atoi(v[6]) || atoi(v[7]) ? 1 : 0;
    }
    printf("objectfs: %s objects (%s files, %s directories)\n", v[0], v[1], v[2]);
    printf("  %s blocks read, decrypted and checksum-verified in %lu ms\n", v[3], ms);
    printf("  %s extents; %s files stored in more than one extent (defrag rewrites them)\n", v[4], v[5]);
    int bad = atoi(v[6]) + atoi(v[7]);
    for (const char *p = reply; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        if (!strncmp(p, "corrupt_path=", 13)) printf("  \x1b[31mcorrupt\x1b[0m %.*s\n", (int)strcspn(p + 13, "\n"), p + 13);
        if (!strncmp(p, "orphan_path=", 12)) printf("  \x1b[33morphan\x1b[0m  %.*s\n", (int)strcspn(p + 12, "\n"), p + 12);
    }
    printf(bad ? "  \x1b[31m%d problem(s) found\x1b[0m\n" : "  \x1b[32mclean\x1b[0m: no corrupt blocks, no orphans\n", bad);
    return bad ? 1 : 0;
}
