/* df - ObjectFS volume usage. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: df [-h] [--json]\n")) return 0;
    int human = 0, json = 0;
    for (int i = 1; i < argc; ++i) { if (!strcmp(argv[i], "-h")) human = 1; if (!strcmp(argv[i], "--json")) json = 1; }
    emuru_storage_info s;
    if (emuru_system_storage(&s) < 0) { cu_error("df", "storage statistics unavailable"); return 1; }
    uint64_t total = s.total_blocks * s.block_size, freeb = s.free_blocks * s.block_size, used = total - freeb;
    unsigned pct = total ? (unsigned)((used * 100 + total - 1) / total) : 0;
    if (json) {
        printf("{\"filesystem\": \"objectfs\", \"mount\": \"/\", \"size\": %llu, \"used\": %llu, \"available\": %llu, "
               "\"use_percent\": %u, \"objects\": %llu, \"transactions\": %llu, \"checkpoints\": %llu, "
               "\"journal_used\": %llu, \"journal_total\": %llu, \"fragmentation_bp\": %u}\n",
               (unsigned long long)total, (unsigned long long)used, (unsigned long long)freeb, pct,
               (unsigned long long)s.objects, (unsigned long long)s.transactions, (unsigned long long)s.checkpoints,
               (unsigned long long)s.journal_used, (unsigned long long)s.journal_total, s.fragmentation_bp);
        return 0;
    }
    char a[24], b[24], c[24];
    if (human) { cu_human(total, a, sizeof a); cu_human(used, b, sizeof b); cu_human(freeb, c, sizeof c); }
    else {
        snprintf(a, sizeof a, "%llu", (unsigned long long)(total / 1024));
        snprintf(b, sizeof b, "%llu", (unsigned long long)(used / 1024));
        snprintf(c, sizeof c, "%llu", (unsigned long long)(freeb / 1024));
    }
    printf("%-12s %10s %10s %10s %5s  %s\n", "Filesystem", human ? "Size" : "1K-blocks", "Used", "Avail", "Use%", "Mounted on");
    printf("%-12s %10s %10s %10s %4u%%  %s\n", "objectfs", a, b, c, pct, "/");
    printf("\n%llu objects, %llu transactions, %llu checkpoints, journal %llu/%llu blocks\n",
           (unsigned long long)s.objects, (unsigned long long)s.transactions, (unsigned long long)s.checkpoints,
           (unsigned long long)s.journal_used, (unsigned long long)s.journal_total);
    printf("free space %u.%02u%% fragmented (defrag --dry-run for files)\n", s.fragmentation_bp / 100, s.fragmentation_bp % 100);
    return 0;
}
