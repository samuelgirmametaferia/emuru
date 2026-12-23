/* Emuru system-call layer: numbers, request structures and thin wrappers.
 * Applications normally use libc; this header is the documented raw ABI. */
#ifndef EMURU_SYSCALL_H
#define EMURU_SYSCALL_H
#include <stdint.h>
#include <stddef.h>

enum {
    SYS_EXIT = 0, SYS_CONSOLE_WRITE = 1, SYS_DISPLAY_SUBMIT = 2, SYS_INPUT_READ = 3,
    SYS_ARK = 4, SYS_PROCESS = 5, SYS_PIPE = 6, SYS_FILE = 7, SYS_CAP_CLOSE = 8,
    SYS_SURFACE = 9, SYS_WAITSET = 10, SYS_TRACE = 11,
    SYS_RAYLEIGH = 12, SYS_WINDOW = 13, SYS_MEMORY = 14, SYS_TIME = 15, SYS_SYSTEM = 16, SYS_NET = 17, SYS_TOPIC = 18,
};

/* Capability-style call: rdi=cap rsi=op rdx=rights r10=buf r8=len r9=principal. */
long emuru_syscall(uint64_t number, uint64_t capability, uint64_t operation,
                   uint64_t rights, const void *buffer, uint64_t length,
                   uint64_t principal);
/* Desktop-era call: rdi=op rsi=arg r10=buf r8=len. */
long emuru_call(uint64_t number, uint64_t operation, uint64_t argument,
                const void *buffer, uint64_t length);

/* Process control */
enum { PROCESS_SPAWN_OP = 1, PROCESS_WAIT_OP = 2, PROCESS_REAP_OP = 3, PROCESS_KILL_OP = 4 };
enum { PROCESS_SPAWN_RIGHT = 1, PROCESS_WAIT_RIGHT = 2 };
enum {
    SPAWN_CONSOLE = 1 << 0, SPAWN_STDIN_PIPE = 1 << 1, SPAWN_GPU = 1 << 2,
    SPAWN_FS_READ = 1 << 3, SPAWN_INPUT = 1 << 4, SPAWN_LAUNCHER = 1 << 5,
    SPAWN_FS_WRITE = 1 << 6, SPAWN_ARK = 1 << 7, SPAWN_TRACE = 1 << 8,
    SPAWN_LEASE = 1 << 9, SPAWN_NET = 1 << 10, SPAWN_TOPICS = 1 << 11,
};
/* Rights on the process-control capability spawn returns to the parent. */
enum { PROCESS_CONTROL_TERMINATE_RIGHT = 1, PROCESS_CONTROL_INSPECT_RIGHT = 2 };
enum { PROCESS_PIPE_OP = 5 };
typedef struct __attribute__((packed)) {
    uint16_t version, flags, path_length, ext_length;
    char path[96];
    uint64_t pid, result;
    uint64_t stdin_capability, stdout_capability, gpu_capability;
    uint64_t filesystem_capability, input_capability;
    uint64_t ark_capability;       /* in: parent's ark capability (SPAWN_ARK) */
    uint64_t control_capability;   /* out: process-control capability */
    uint64_t network_capability;   /* in: parent's network capability (SPAWN_NET) */
    uint64_t topic_capability;     /* in: parent's topic space (SPAWN_TOPICS) */
    /* Arguments, NUL, NAME=VALUE entries, empty entry. */
    char ext[1536];
} emuru_spawn_request;
#define EMURU_SPAWN_EXT_BYTES 1536

/* Pipes and files */
enum { PIPE_READ_OP = 1, PIPE_WRITE_OP = 2, PIPE_WAIT_OP = 3, PIPE_READ_RIGHT = 1, PIPE_WRITE_RIGHT = 2 };
enum { FS_OPEN_OP = 1, FS_READ_OP = 2, FS_WRITE_OP = 3, FS_LIST_OP = 4, FS_MKDIR_OP = 5, FS_IS_DIR_OP = 6, FS_DELETE_OP = 7 };
enum { ROOT_OPEN_RIGHT = 1, ROOT_LIST_RIGHT = 2, ROOT_CREATE_RIGHT = 4 };
enum { FILE_READ_RIGHT = 1, FILE_WRITE_RIGHT = 2 };
enum { FS_OPEN_READ = 1, FS_OPEN_WRITE = 2, FS_OPEN_CREATE = 4, FS_OPEN_TRUNCATE = 8 };
typedef struct __attribute__((packed)) {
    uint16_t version, flags, path_length, reserved;
    char path[128];
    uint64_t file_capability;
} emuru_file_open_request;
typedef struct __attribute__((packed)) {
    uint16_t version, flags;
    uint32_t reserved;
    uint64_t offset, buffer, length;
} emuru_file_io_request;
typedef struct __attribute__((packed)) {
    uint16_t version, flags, path_length, reserved;
    char path[128];
    uint64_t output, output_bytes;
} emuru_namespace_request;
typedef struct __attribute__((packed)) {
    uint16_t name_length;
    uint8_t kind;
    uint8_t reserved;
    uint64_t size;
    char name[128];
} emuru_directory_record;

/* Memory / time / system */
enum { MEMORY_MAP = 1, MEMORY_UNMAP = 2 };
enum { TIME_NOW_US = 0, TIME_SLEEP_US = 1, TIME_YIELD = 2, TIME_UNIX = 3, TIME_CYCLES_PER_US = 4 };
enum { SYSTEM_INFO = 0, SYSTEM_PROCESSES = 1, SYSTEM_LOG = 2, SYSTEM_PCI = 3, SYSTEM_CPU = 4, SYSTEM_TRACE = 5,
       SYSTEM_STORAGE = 6, SYSTEM_RANDOM = 7 };
typedef struct {
    uint64_t block_size, total_blocks, free_blocks, objects, transactions;
    uint64_t journal_used, journal_total, checkpoints;
    uint32_t fragmentation_bp, journal_bank;
} emuru_storage_info;
typedef struct {
    uint64_t uptime_us, memory_total, memory_free;
    uint32_t cpus, processes, gpu_backend, reserved;
    uint64_t gpu_frames;
} emuru_system_info;
typedef struct {
    uint64_t pid, parent, started_us;
    uint32_t state, held;           /* held: SPAWN_* bits of the authority it has right now */
    char name[48];
    uint64_t cpu_us;                /* CPU time used so far, all threads */
} emuru_process_info;

typedef struct {
    uint8_t bus, device, function, class_code, subclass, prog_if, revision, reserved;
    uint16_t vendor_id, device_id;
    uint32_t reserved2;
} emuru_pci_info;
typedef struct {
    char brand[48], vendor[16];
    uint32_t family, model, stepping, features, tsc_mhz, cores;
} emuru_cpu_info;
/* features bits */
enum { EMURU_CPU_SSE42 = 1, EMURU_CPU_AVX = 2, EMURU_CPU_AES = 4, EMURU_CPU_POPCNT = 8,
       EMURU_CPU_X2APIC = 16, EMURU_CPU_RDRAND = 32, EMURU_CPU_AVX2 = 64 };
typedef struct {
    uint64_t sequence, tsc;
    uint16_t event, cpu;
    uint32_t reserved;
    uint64_t value;
} emuru_trace_record;

#endif
