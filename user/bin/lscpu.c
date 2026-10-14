/* lscpu - processor identification. */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: lscpu [--json]\n")) return 0;
    emuru_cpu_info c;
    emuru_system_info s;
    if (emuru_system_cpu(&c) < 0 || emuru_system_query(&s) < 0) { cu_error("lscpu", "unavailable"); return 1; }
    int json = argc > 1 && !strcmp(argv[1], "--json");
    const char *f[] = { "sse4.2", "avx", "aes", "popcnt" };
    if (json) {
        printf("{\"model\": \"%s\", \"vendor\": \"%s\", \"cores\": %u, \"tsc_mhz\": %u, \"features\": [", c.brand, c.vendor, s.cpus, c.tsc_mhz);
        int first = 1;
        for (int i = 0; i < 4; ++i) if (c.features & (1u << i)) { printf("%s\"%s\"", first ? "" : ", ", f[i]); first = 0; }
        printf("]}\n");
        return 0;
    }
    printf("Model:     %s\nVendor:    %s\nFamily:    %u  Model %u  Stepping %u\nCPUs:      %u\nTSC:       %u MHz\nFeatures: ",
           c.brand, c.vendor, c.family, c.model, c.stepping, s.cpus, c.tsc_mhz);
    for (int i = 0; i < 4; ++i) if (c.features & (1u << i)) printf(" %s", f[i]);
    putchar('\n');
    return 0;
}
