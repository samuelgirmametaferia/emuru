/* trace - export the kernel's per-CPU latency trace rings.
 *
 *   trace export FILE     write every CPU's ring as versioned pages
 *   trace cpus            number of CPUs with a trace ring
 *
 * Reading traces is a right on the ark capability (TRACE_READ). Nobody has it
 * by default: it is handed down explicitly from pid 1 to the shell and from
 * the shell only to this tool. The page format is documented in
 * docs/performance-measurement.md and parsed by tools/ on the host. */
#include "cu.h"
#include <string.h>
#include <emuru/bootstrap.h>

enum { TRACE_SNAPSHOT_OP = 1, TRACE_CPU_COUNT_OP = 4, TRACE_READ_RIGHT = 1 << 1 };

typedef struct {
    uint16_t version, record_size, cpu, reserved;
    uint64_t after_sequence, next_sequence;
    uint32_t count, dropped;
} trace_header;
typedef struct {
    uint64_t sequence, tsc;
    uint16_t event, cpu;
    uint32_t reserved;
    uint64_t value;
} trace_record;
typedef struct {
    trace_header header;
    trace_record records[64];
} trace_page;

static long trace_call(uint64_t op, void *buffer, uint64_t length) {
    const emuru_environment *env = emuru_env();
    return emuru_syscall(SYS_TRACE, env->ark, op, TRACE_READ_RIGHT, buffer, length, env->principal);
}

int main(int argc, char **argv) {
    static const char usage[] = "usage: trace export FILE | trace cpus\n";
    if (cu_help(argc, argv, usage)) return 0;
    if (!emuru_env()->ark) { cu_error("trace", "no ark capability was granted to this process"); return 126; }
    long cpus = trace_call(TRACE_CPU_COUNT_OP, 0, 0);
    if (cpus < 0) { cu_error("trace", "this process was not granted the trace-read right (%ld)", cpus); return 126; }
    if (argc == 2 && !strcmp(argv[1], "cpus")) { printf("%ld\n", cpus); return 0; }
    if (argc != 3 || strcmp(argv[1], "export")) { fputs(usage, stderr); return 2; }
    if (cpus <= 0 || cpus > 64) { cu_error("trace", "invalid kernel CPU count %ld", cpus); return 1; }
    char abs[CU_PATH];
    if (cu_resolve(argv[2], abs, sizeof(abs))) { cu_error("trace", "%s: path too long", argv[2]); return 1; }
    emuru_file file;
    if (emuru_namespace_open(emuru_root_namespace(), abs, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &file) < 0) {
        cu_error("trace", "%s: cannot create", argv[2]);
        return 1;
    }
    static trace_page page;
    uint64_t offset = 0, dropped = 0, records = 0;
    for (uint16_t cpu = 0; cpu < (uint16_t)cpus; ++cpu) {
        uint64_t after = UINT64_MAX;
        for (;;) {
            memset(&page, 0, sizeof(page));
            page.header.version = 1;
            page.header.record_size = sizeof(trace_record);
            page.header.cpu = cpu;
            page.header.after_sequence = after;
            long bytes = trace_call(TRACE_SNAPSHOT_OP, &page, sizeof(page));
            if (bytes < (long)sizeof(trace_header)) { cu_error("trace", "kernel export failed (%ld)", bytes); emuru_object_close(file.token); return 1; }
            if (!page.header.count) break;
            if (emuru_file_write(file, offset, &page, (size_t)bytes) != bytes) {
                cu_error("trace", "write failed");
                emuru_object_close(file.token);
                return 1;
            }
            offset += (uint64_t)bytes;
            records += page.header.count;
            dropped += page.header.dropped;
            after = page.header.next_sequence;
            if (page.header.count < 64) break;
        }
    }
    emuru_object_close(file.token);
    printf("trace: %llu records from %ld trace rings, %llu bytes, %llu dropped -> %s\n", (unsigned long long)records, cpus,
           (unsigned long long)offset, (unsigned long long)dropped, abs);
    return 0;
}
