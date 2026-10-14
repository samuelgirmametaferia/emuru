/* fetch - system summary (also installed as neofetch). */
#include "cu.h"
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: fetch [--json]\n")) return 0;
    emuru_system_info s;
    emuru_cpu_info c;
    emuru_storage_info st;
    if (emuru_system_query(&s) < 0) return 1;
    int have_cpu = emuru_system_cpu(&c) >= 0;
    int have_st = emuru_system_storage(&st) >= 0;
    uint64_t up = s.uptime_us / 1000000;
    uint64_t used = s.memory_total - s.memory_free;
    if (argc > 1 && !strcmp(argv[1], "--json")) {
        printf("{\"os\": \"Emuru\", \"kernel\": \"Rust x86_64\", \"cpu\": \"%s\", \"cpus\": %u, \"memory_total\": %llu, "
               "\"memory_used\": %llu, \"uptime_seconds\": %llu, \"processes\": %u, \"gpu_backend\": %u}\n",
               have_cpu ? c.brand : "", s.cpus, (unsigned long long)s.memory_total, (unsigned long long)used,
               (unsigned long long)up, s.processes, s.gpu_backend);
        return 0;
    }
    int color = cu_tty();
    const char *a = color ? "\x1b[1;35m" : "", *b = color ? "\x1b[1;36m" : "", *r = color ? CU_RESET : "";
    char mem_t[24], mem_u[24], disk_u[24], disk_t[24];
    cu_human(s.memory_total, mem_t, sizeof mem_t);
    cu_human(used, mem_u, sizeof mem_u);
    printf("%s  ___  ___  %s%s%s@%semuru%s\n", a, r, b, "system", b, r);
    printf("%s | __|| _ \\ %s OS      %sEmuru (Rust kernel, C libc, ark capabilities)\n", a, b, r);
    printf("%s | _| |  _/ %s Uptime  %s%llud %lluh %llum\n", a, b, r, (unsigned long long)(up / 86400),
           (unsigned long long)(up / 3600 % 24), (unsigned long long)(up / 60 % 60));
    printf("%s |___||_|   %s CPU     %s%s x%u\n", a, b, r, have_cpu ? c.brand : "unknown", s.cpus);
    printf("%s            %s Memory  %s%s / %s\n", a, b, r, mem_u, mem_t);
    if (have_st) {
        cu_human((st.total_blocks - st.free_blocks) * st.block_size, disk_u, sizeof disk_u);
        cu_human(st.total_blocks * st.block_size, disk_t, sizeof disk_t);
        printf("%s            %s Disk    %sObjectFS %s / %s\n", a, b, r, disk_u, disk_t);
    }
    printf("%s            %s Shell   %semuru sh, %u processes\n", a, b, r, s.processes);
    return 0;
}
