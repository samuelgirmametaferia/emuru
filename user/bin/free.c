/* free - physical memory. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: free [-h] [--json]\n")) return 0;
    int human = 0, json = 0;
    for (int i = 1; i < argc; ++i) { if (!strcmp(argv[i], "-h")) human = 1; if (!strcmp(argv[i], "--json")) json = 1; }
    emuru_system_info info;
    if (emuru_system_query(&info) < 0) { cu_error("free", "memory statistics unavailable"); return 1; }
    uint64_t used = info.memory_total - info.memory_free;
    if (json) {
        printf("{\"total\": %llu, \"used\": %llu, \"free\": %llu}\n", (unsigned long long)info.memory_total,
               (unsigned long long)used, (unsigned long long)info.memory_free);
        return 0;
    }
    char a[24], b[24], c[24];
    if (human) { cu_human(info.memory_total, a, sizeof a); cu_human(used, b, sizeof b); cu_human(info.memory_free, c, sizeof c); }
    else {
        snprintf(a, sizeof a, "%llu", (unsigned long long)(info.memory_total / 1024));
        snprintf(b, sizeof b, "%llu", (unsigned long long)(used / 1024));
        snprintf(c, sizeof c, "%llu", (unsigned long long)(info.memory_free / 1024));
    }
    printf("%-6s %12s %12s %12s\n", "", "total", "used", "free");
    printf("%-6s %12s %12s %12s\n", "Mem:", a, b, c);
    return 0;
}
