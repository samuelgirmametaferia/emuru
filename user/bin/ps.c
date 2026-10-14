/* ps - processes on this system. */
#include "cu.h"
#include <string.h>

static const char usage[] = "usage: ps [-e] [--json]\n  Lists every process with its parent and name.\n";

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    int json = 0;
    for (int i = 1; i < argc; ++i) if (!strcmp(argv[i], "--json")) json = 1;
    static emuru_process_info list[128];
    long n = emuru_system_processes(list, 128);
    if (n < 0) { cu_error("ps", "process table unavailable"); return 1; }
    uint64_t now = emuru_time_us();
    if (json) {
        printf("[");
        for (long i = 0; i < n; ++i)
            printf("%s\n  {\"pid\": %llu, \"ppid\": %llu, \"name\": \"%s\", \"age_ms\": %llu}", i ? "," : "",
                   (unsigned long long)list[i].pid, (unsigned long long)list[i].parent, list[i].name,
                   (unsigned long long)((now - list[i].started_us) / 1000));
        printf("\n]\n");
        return 0;
    }
    int color = cu_tty();
    printf("%s%6s %6s %9s  %s%s\n", color ? CU_BOLD : "", "PID", "PPID", "AGE", "COMMAND", color ? CU_RESET : "");
    for (long i = 0; i < n; ++i) {
        uint64_t age = (now - list[i].started_us) / 1000000;
        char text[24];
        if (age >= 3600) snprintf(text, sizeof(text), "%lluh%02llum", (unsigned long long)(age / 3600), (unsigned long long)(age / 60 % 60));
        else snprintf(text, sizeof(text), "%llum%02llus", (unsigned long long)(age / 60), (unsigned long long)(age % 60));
        printf("%6llu %6llu %9s  %s\n", (unsigned long long)list[i].pid, (unsigned long long)list[i].parent, text, list[i].name);
    }
    return 0;
}
