/* uptime - how long the system has run. */
#include "cu.h"
#include <string.h>
int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: uptime [-p] [--json]\n")) return 0;
    emuru_system_info info;
    if (emuru_system_query(&info) < 0) return 1;
    uint64_t s = info.uptime_us / 1000000;
    int json = argc > 1 && !strcmp(argv[1], "--json");
    if (json) { printf("{\"uptime_seconds\": %llu, \"processes\": %u, \"cpus\": %u}\n", (unsigned long long)s, info.processes, info.cpus); return 0; }
    printf("up %llu days, %llu:%02llu:%02llu, %u processes, %u cpus\n", (unsigned long long)(s / 86400),
           (unsigned long long)(s / 3600 % 24), (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60),
           info.processes, info.cpus);
    return 0;
}
