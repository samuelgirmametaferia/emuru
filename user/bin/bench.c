/* bench - what the kernel's hot paths cost, measured from user space.
 *
 *   bench            every measurement, as a table
 *   bench --json     the same, one JSON object per line
 *   bench --log      also copies each line to the serial log
 *   bench NAME...    only the measurements whose name starts with NAME
 *
 * Each line is a distribution, never an average: p50, p99 and the maximum,
 * from the time-stamp counter. Numbers taken inside a virtual machine include
 * whatever the host did to it; compare runs on the same host only. */
#include "cu.h"
#include <emuru/bootstrap.h>
#include <stdlib.h>
#include <string.h>

static int json, to_log, selected_count;
static char **selected;
static uint64_t cycles_per_us;

static inline uint64_t tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static int wanted(const char *name) {
    if (!selected_count) return 1;
    for (int i = 0; i < selected_count; ++i)
        if (!strncmp(name, selected[i], strlen(selected[i]))) return 1;
    return 0;
}

static int by_value(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void report(const char *name, uint64_t *samples, int count, const char *what) {
    qsort(samples, (size_t)count, sizeof(*samples), by_value);
    double scale = 1000.0 / (double)cycles_per_us;
    double p50 = (double)samples[count / 2] * scale;
    double p99 = (double)samples[(int)((long)count * 99 / 100)] * scale;
    double worst = (double)samples[count - 1] * scale;
    if (to_log) emuru_log("bench %s n=%d p50_ns=%d p99_ns=%d max_ns=%d", name, count, (int)p50, (int)p99, (int)worst);
    if (json)
        printf("{\"name\":\"%s\",\"samples\":%d,\"p50_ns\":%.0f,\"p99_ns\":%.0f,\"max_ns\":%.0f}\n", name, count, p50, p99, worst);
    else
        printf("%-18s %10.2f %10.2f %12.2f  %s\n", name, p50 / 1000, p99 / 1000, worst / 1000, what);
    fflush(stdout);
}

/* The far end of the pipe measurements: returns every byte it is given. */
static int echo_child(void) {
    emuru_pipe in = { emuru_env()->stdin_pipe }, out = { emuru_env()->stdout_pipe };
    char buffer[4096];
    for (;;) {
        long n = emuru_pipe_read(in, buffer, sizeof(buffer));
        if (n == EMURU_EAGAIN) { emuru_pipe_wait(in, 50000); continue; }
        if (n <= 0) return 0;
        for (long done = 0; done < n;) {
            long w = emuru_pipe_write(out, buffer + done, (size_t)(n - done));
            if (w == EMURU_EAGAIN) { emuru_yield(); continue; }
            if (w < 0) return 0;
            done += w;
        }
    }
}

static void pipe_round_trip(uint64_t *s) {
    emuru_pipe r, w;
    emuru_process child;
    if (emuru_pipe_create(&r, &w) < 0 ||
        emuru_process_spawn("/system/bin/bench", "bench --echo", 0, r, &child) < 0) return;
    char message[64] = "ping";
    enum { N = 4000 };
    for (int i = 0; i < N + 100; ++i) {
        uint64_t t = tsc();
        emuru_pipe_write(w, message, sizeof(message));
        long got = 0;
        while (got < (long)sizeof(message)) {
            long n = emuru_pipe_read(child.output, message, sizeof(message) - (size_t)got);
            if (n == EMURU_EAGAIN) { emuru_pipe_wait(child.output, 50000); continue; }
            if (n <= 0) break;
            got += n;
        }
        if (i >= 100) s[i - 100] = tsc() - t;
    }
    report("pipe-roundtrip", s, N, "64 bytes to another process and back, both asleep");
    emuru_object_close(w.token);
    emuru_process_wait(child.pid);
    emuru_process_reap(child.pid);
}

int main(int argc, char **argv) {
    static const char usage[] = "usage: bench [--json] [--log] [NAME...]\n";
    if (cu_help(argc, argv, usage)) return 0;
    if (argc > 1 && !strcmp(argv[1], "--echo")) return echo_child();
    if (argc > 1 && !strcmp(argv[1], "--exit")) return 0;
    int first = 1;
    for (; first < argc && !strncmp(argv[first], "--", 2); ++first) {
        if (!strcmp(argv[first], "--json")) json = 1;
        else if (!strcmp(argv[first], "--log")) to_log = 1;
        else { fputs(usage, stderr); return 2; }
    }
    selected = argv + first;
    selected_count = argc - first;
    cycles_per_us = (uint64_t)emuru_call(SYS_TIME, TIME_CYCLES_PER_US, 0, 0, 0);
    uint64_t *s = malloc(sizeof(uint64_t) * 100000);
    if (!s || !cycles_per_us) return 1;
    if (!json) printf("%-18s %10s %10s %12s\n", "microseconds", "p50", "p99", "max");

    if (wanted("syscall")) {
        for (int i = 0; i < 100000; ++i) {
            uint64_t t = tsc();
            emuru_call(SYS_TIME, TIME_CYCLES_PER_US, 0, 0, 0);
            s[i] = tsc() - t;
        }
        report("syscall", s, 100000, "enter the kernel and return");
    }
    if (wanted("capability")) {
        emuru_pipe r, w;
        emuru_pipe_create(&r, &w);
        char byte;
        for (int i = 0; i < 100000; ++i) {
            uint64_t t = tsc();
            emuru_pipe_read(r, &byte, 1);
            s[i] = tsc() - t;
        }
        report("capability", s, 100000, "one capability-checked call on an empty pipe");
        char block[4096];
        memset(block, 7, sizeof(block));
        for (int i = 0; i < 20000; ++i) {
            uint64_t t = tsc();
            emuru_pipe_write(w, block, sizeof(block));
            emuru_pipe_read(r, block, sizeof(block));
            s[i] = tsc() - t;
        }
        report("capability-4k", s, 20000, "4 KiB through a pipe, one process");
        emuru_object_close(r.token);
        emuru_object_close(w.token);
    }
    if (wanted("pipe")) pipe_round_trip(s);
    if (wanted("sleep")) {
        for (int i = 0; i < 1000; ++i) {
            uint64_t t = tsc();
            emuru_sleep_us(1000);
            uint64_t took = tsc() - t, asked = 1000 * cycles_per_us;
            s[i] = took > asked ? took - asked : 0;
        }
        report("sleep-late", s, 1000, "how late a 1 ms sleep wakes");
    }
    if (wanted("spawn")) {
        int n = 0;
        for (int i = 0; i < 200; ++i) {
            emuru_process child;
            emuru_pipe none = { 0 };
            uint64_t t = tsc();
            if (emuru_process_spawn("/system/bin/bench", "bench --exit", 0, none, &child) < 0) break;
            emuru_process_wait(child.pid);
            s[n++] = tsc() - t;
            emuru_object_close(child.output.token);
            emuru_object_close(child.control);
            emuru_process_reap(child.pid);
        }
        if (n) report("spawn", s, n, "start a program, let it exit, collect it");
    }
    if (wanted("file")) {
        emuru_file f;
        char block[4096];
        if (emuru_namespace_open(emuru_root_namespace(), "/system/bin/bench", EMURU_OPEN_READ, &f) >= 0) {
            for (int i = 0; i < 5000; ++i) {
                uint64_t t = tsc();
                emuru_file_read(f, (uint64_t)(i % 8) * 4096, block, sizeof(block));
                s[i] = tsc() - t;
            }
            report("file-read-4k", s, 5000, "4 KiB from the object store");
            emuru_object_close(f.token);
        }
        for (int i = 0; i < 2000; ++i) {
            uint64_t t = tsc();
            if (emuru_namespace_open(emuru_root_namespace(), "/system/bin/bench", EMURU_OPEN_READ, &f) >= 0) emuru_object_close(f.token);
            s[i] = tsc() - t;
        }
        report("file-open", s, 2000, "open and close, with the authority check");
    }
    if (wanted("malloc")) {
        static void *slot[256];
        uint32_t x = 1;
        for (int i = 0; i < 100000; ++i) {
            x = x * 1103515245u + 12345u;
            uint32_t k = (x >> 16) & 255, size = 16u + ((x >> 8) & 2047);
            uint64_t t = tsc();
            free(slot[k]);
            slot[k] = malloc(size);
            s[i] = tsc() - t;
        }
        report("malloc", s, 100000, "free one block, allocate another");
    }
    return 0;
}
