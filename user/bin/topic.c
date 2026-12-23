/* topic - look at the topics on this machine.
 *
 *   topic                 every topic: kind, size, records, who is on it
 *   topic echo NAME [N]   print N records (default: until stopped)
 *   topic rate NAME       records per second, measured over one second
 *   topic bench [BYTES]   latency and throughput of a stream, in this process */
#include "cu.h"
#include <emuru/topic.h>
#include <stdlib.h>
#include <string.h>

static uint64_t mhz(void) {
    uint64_t v = (uint64_t)emuru_call(SYS_TIME, TIME_CYCLES_PER_US, 0, 0, 0);
    return v ? v : 1;
}

static int bench(size_t bytes) {
    emuru_topic out, in;
    long r = emuru_topic_advertise("/bench/stream", bytes, 16, &out);
    if (!r) r = emuru_topic_subscribe("/bench/stream", &in);
    if (r < 0) { cu_error("topic", "cannot open a stream of %lu bytes (%ld)", (unsigned long)bytes, r); return 1; }
    enum { ROUNDS = 100000 };
    uint64_t seen = 0, start = __builtin_ia32_rdtsc();
    for (int i = 0; i < ROUNDS; ++i) {
        *(volatile uint64_t *)emuru_topic_loan(&out) = (uint64_t)i;
        emuru_topic_publish(&out);
        emuru_record record;
        if (emuru_topic_next(&in, &record) && *(const uint64_t *)record.data == (uint64_t)i) ++seen;
    }
    uint64_t spent = __builtin_ia32_rdtsc() - start;
    double ns = (double)spent * 1000.0 / (double)mhz() / ROUNDS;
    printf("%lu-byte records: %.0f ns each, published in place and read in place; %lu of %d arrived\n",
           (unsigned long)bytes, ns, (unsigned long)seen, ROUNDS);
    return seen == ROUNDS ? 0 : 1;
}

int main(int argc, char **argv) {
    static const char usage[] = "usage: topic | topic echo NAME [N] | topic rate NAME | topic bench [BYTES]\n";
    if (cu_help(argc, argv, usage)) return 0;
    if (argc == 1) {
        static char text[16384];
        long r = emuru_topic_list(text, sizeof(text));
        if (r < 0) { cu_error("topic", "this program was not granted topics (%ld)", r); return 1; }
        printf("%-24s %-8s %8s %10s %4s %4s  %s\n", "TOPIC", "KIND", "BYTES", "RECORDS", "PUB", "SUB", "HELD BY");
        for (char *line = strtok(text, "\n"); line; line = strtok(0, "\n")) {
            char *field[7] = { 0 };
            for (int i = 0; i < 7 && line; ++i) {
                field[i] = line;
                line = strchr(line, '\t');
                if (line) *line++ = 0;
            }
            if (field[6]) printf("%-24s %-8s %8s %10s %4s %4s  %s\n", field[0], field[1], field[2], field[3], field[4], field[5], field[6]);
        }
        return 0;
    }
    if (!strcmp(argv[1], "bench")) return bench(argc > 2 ? strtoul(argv[2], 0, 10) : 1u << 20);
    if (argc < 3 || (strcmp(argv[1], "echo") && strcmp(argv[1], "rate"))) { fputs(usage, stderr); return 2; }
    emuru_topic t;
    long r = emuru_topic_subscribe(argv[2], &t);
    if (r < 0) { cu_error("topic", r == EMURU_ENOENT ? "%s: no such topic" : "%s: cannot subscribe", argv[2]); return 1; }
    if (argv[1][0] == 'r') {
        emuru_record record;
        emuru_topic_latest(&t, &record);
        uint64_t first = t.count, began = emuru_time_us();
        emuru_sleep_us(1000000);
        emuru_topic_latest(&t, &record);
        printf("%.1f records/s\n", (double)(t.count - first) * 1e6 / (double)(emuru_time_us() - began));
        return 0;
    }
    long left = argc > 3 ? strtol(argv[3], 0, 10) : -1;
    while (left) {
        emuru_record record;
        if (!emuru_topic_next(&t, &record)) {
            if (emuru_topic_wait(&t, 1000000) < 0) return 1;
            continue;
        }
        printf("%8lu  %s%s", (unsigned long)record.sequence, record.flags & EMURU_RECORD_HOLD ? "HOLD " : "",
               record.flags & EMURU_RECORD_CLAMPED ? "clamped " : "");
        if (t.kind == EMURU_TOPIC_COMMAND) {
            for (unsigned i = 0; i < t.axes; ++i) printf("%9.4f", emuru_command_value(&record, i));
        } else {
            const unsigned char *p = record.data;
            for (unsigned i = 0; i < record.length && i < 32; ++i) printf("%02x%s", p[i], i % 8 == 7 ? " " : "");
        }
        printf("\n");
        if (left > 0) --left;
    }
    return 0;
}
