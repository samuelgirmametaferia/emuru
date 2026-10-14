/* top - process list refreshed in place. 'q' or Ctrl-C quits. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: top [-n ITERATIONS] [-d SECONDS]\n")) return 0;
    int iterations = 0;
    double delay = 1.0;
    for (int i = 1; i + 1 < argc; ++i) {
        if (!strcmp(argv[i], "-n")) iterations = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "-d")) delay = atof(argv[i + 1]);
    }
    static emuru_process_info list[128];
    int color = cu_tty();
    for (int round = 0; !iterations || round < iterations; ++round) {
        emuru_system_info s;
        emuru_system_query(&s);
        long n = emuru_system_processes(list, 128);
        if (color && round) fputs("\x1b[H\x1b[J", stdout);
        char t[24], u[24];
        cu_human(s.memory_total, t, sizeof t);
        cu_human(s.memory_total - s.memory_free, u, sizeof u);
        uint64_t up = s.uptime_us / 1000000;
        printf("up %llum%02llus  %u processes  %u cpus  mem %s/%s\n\n", (unsigned long long)(up / 60),
               (unsigned long long)(up % 60), s.processes, s.cpus, u, t);
        printf("%s%6s %6s  %s%s\n", color ? CU_BOLD : "", "PID", "PPID", "COMMAND", color ? CU_RESET : "");
        int shown = 0;
        for (long i = 0; i < n && shown < cu_lines() - 5; ++i, ++shown)
            printf("%6llu %6llu  %s\n", (unsigned long long)list[i].pid, (unsigned long long)list[i].parent, list[i].name);
        fflush(stdout);
        if (iterations && round + 1 >= iterations) break;
        emuru_sleep_us((uint64_t)(delay * 1000000.0));
    }
    return 0;
}
