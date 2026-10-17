/* top - processes by CPU use, refreshed in place.
 *
 *   top [-n ITERATIONS] [-d SECONDS]
 *
 * CPU% is the share of one processor each process used since the previous
 * refresh (the scheduler charges every context switch to the process that
 * leaves the CPU); TIME is its total. The first screen covers the time since
 * each process started. Sorted busiest first.
 */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

#define MAXP 128

typedef struct { uint64_t pid, cpu_us; } sample;

static emuru_process_info list[MAXP];
static sample previous[MAXP];
static int previous_count;
static double percent[MAXP];
static int order[MAXP];

static uint64_t previous_cpu(uint64_t pid, int *found) {
    for (int i = 0; i < previous_count; ++i)
        if (previous[i].pid == pid) { *found = 1; return previous[i].cpu_us; }
    *found = 0;
    return 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: top [-n ITERATIONS] [-d SECONDS]\n")) return 0;
    int iterations = 0;
    double delay = 1.0;
    for (int i = 1; i + 1 < argc; ++i) {
        if (!strcmp(argv[i], "-n")) iterations = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "-d")) delay = atof(argv[i + 1]);
    }
    int color = cu_tty();
    uint64_t last_us = 0;
    for (int round = 0; !iterations || round < iterations; ++round) {
        emuru_system_info s;
        emuru_system_query(&s);
        long n = emuru_system_processes(list, MAXP);
        if (n < 0) n = 0;
        uint64_t now = emuru_time_us();
        double busy = 0;
        for (long i = 0; i < n; ++i) {
            int found;
            uint64_t before = previous_cpu(list[i].pid, &found);
            double span = found && last_us ? (double)(now - last_us)
                                            : (double)(now > list[i].started_us ? now - list[i].started_us : 1);
            uint64_t used = list[i].cpu_us > before ? list[i].cpu_us - before : 0;
            /* Too young to say: a few ms over a few ms would read as 50%. */
            percent[i] = span >= 200000 ? 100.0 * (double)used / span : 0;
            busy += percent[i];
            order[i] = (int)i;
        }
        for (long a = 1; a < n; ++a)              /* insertion sort, busiest first */
            for (long b = a; b > 0 && percent[order[b]] > percent[order[b - 1]]; --b) {
                int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t;
            }
        if (color && round) fputs("\x1b[H\x1b[J", stdout);
        char t[24], u[24];
        cu_human(s.memory_total, t, sizeof t);
        cu_human(s.memory_total - s.memory_free, u, sizeof u);
        uint64_t up = s.uptime_us / 1000000;
        printf("up %llum%02llus  %u processes  %u cpus  mem %s/%s  cpu %.1f%% of %u00%%\n\n",
               (unsigned long long)(up / 60), (unsigned long long)(up % 60), s.processes, s.cpus, u, t, busy, s.cpus);
        printf("%s%6s %6s %6s %9s  %s%s\n", color ? CU_BOLD : "", "PID", "PPID", "CPU%", "TIME", "COMMAND",
               color ? CU_RESET : "");
        int shown = 0;
        /* A terminal shows what fits; a file or pipe gets every process. */
        int room = color ? cu_lines() - 5 : MAXP;
        for (long k = 0; k < n && shown < room; ++k, ++shown) {
            long i = order[k];
            uint64_t cs = list[i].cpu_us / 10000;          /* centiseconds */
            char time_text[24];
            snprintf(time_text, sizeof(time_text), "%llu:%02llu.%02llu", (unsigned long long)(cs / 6000),
                     (unsigned long long)(cs / 100 % 60), (unsigned long long)(cs % 100));
            printf("%6llu %6llu %6.1f %9s  %s\n", (unsigned long long)list[i].pid, (unsigned long long)list[i].parent,
                   percent[i], time_text, list[i].name);
        }
        fflush(stdout);
        previous_count = 0;
        for (long i = 0; i < n; ++i) previous[previous_count++] = (sample){ list[i].pid, list[i].cpu_us };
        last_us = now;
        if (iterations && round + 1 >= iterations) break;
        emuru_sleep_us((uint64_t)(delay * 1000000.0));
    }
    return 0;
}
