/* defrag - rewrite fragmented files into single extents.
 *
 * Each file is rewritten copy-on-write in one transaction, so a crash leaves
 * either the old or the new mapping, never a mix. Policy fs.defrag: the owner,
 * elevated (`ark elevate`); `--dry-run` only reports and needs the owner. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>

static const char usage[] = "usage: defrag [--dry-run] [--json]\n";

static long value(const char *text, const char *key) {
    const char *p = strstr(text, key);
    return p ? atol(p + strlen(key) + 1) : 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int dry = 0, json = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--dry-run") || !strcmp(argv[i], "-n")) dry = 1;
        else if (!strcmp(argv[i], "--json")) json = 1;
        else { fputs(usage, stderr); return 2; }
    }
    if (!emuru_env()->ark) { cu_error("defrag", "no ark capability: run from a shell"); return 126; }
    static char reply[2048];
    uint64_t start = emuru_time_us();
    long r = emuru_ark_simple(ARK_FS_DEFRAG, dry ? 1 : 0, 0, 0, reply, sizeof(reply));
    if (r < 0) { cu_error("defrag", "%s", reply); return 1; }
    long files = value(reply, "fragmented_files"), done = value(reply, "rewritten");
    long before = value(reply, "free_space_fragmentation_before_bp"), after = value(reply, "free_space_fragmentation_after_bp");
    unsigned long ms = (unsigned long)((emuru_time_us() - start) / 1000);
    if (json) {
        printf("{\"fragmented_files\": %ld, \"rewritten\": %ld, \"free_fragmentation_before_bp\": %ld, "
               "\"free_fragmentation_after_bp\": %ld, \"dry_run\": %s, \"milliseconds\": %lu}\n",
               files, done, before, after, dry ? "true" : "false", ms);
        return 0;
    }
    if (dry) {
        printf("%ld file(s) are stored in more than one extent; free space is %ld.%02ld%% fragmented\n",
               files, before / 100, before % 100);
        printf("run 'ark elevate' then 'defrag' to rewrite them\n");
        return 0;
    }
    printf("rewrote %ld of %ld fragmented file(s) in %lu ms\n", done, files, ms);
    printf("free-space fragmentation %ld.%02ld%% -> %ld.%02ld%%\n", before / 100, before % 100, after / 100, after % 100);
    return 0;
}
