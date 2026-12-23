/* Emuru object API.
 *
 * Every resource is a typed object named by an unforgeable capability token.
 * There are no file descriptors and no ambient paths: a file is opened through
 * a namespace object the process was granted, reads and writes carry explicit
 * offsets, and every object is closed explicitly (process death closes the
 * rest). These wrappers are thin and allocation-free.
 */
#ifndef EMURU_OBJECT_H
#define EMURU_OBJECT_H
#include <stddef.h>
#include <stdint.h>
#include <emuru/syscall.h>

typedef struct { uint64_t token; } emuru_namespace;
typedef struct { uint64_t token; } emuru_file;
typedef struct { uint64_t token; } emuru_pipe;
/* A spawned child: its pid, the read end of its stdout, and a
 * process-control capability (terminate/inspect) naming exactly it. */
typedef struct { uint64_t pid; emuru_pipe output; uint64_t control; } emuru_process;

#define EMURU_NULL_OBJECT 0

/* Errors are negative status codes (EMURU_E*); success is >= 0. */
enum {
    EMURU_OK = 0, EMURU_ENOENT = -2, EMURU_EAGAIN = -11, EMURU_ENOMEM = -12,
    EMURU_EPERM = -13, EMURU_EFAULT = -14, EMURU_EINVAL = -22, EMURU_EPIPE = -32,
    EMURU_ENOSYS = -38,
};

/* ---- namespaces (ObjectFS) ---------------------------------------------- */
enum { EMURU_OPEN_READ = 1, EMURU_OPEN_WRITE = 2, EMURU_OPEN_CREATE = 4, EMURU_OPEN_TRUNCATE = 8 };
enum { EMURU_ENTRY_DIRECTORY = 1, EMURU_ENTRY_FILE = 2 };
typedef struct {
    char name[128];
    uint32_t kind;
    uint64_t size;
} emuru_entry;

emuru_namespace emuru_root_namespace(void);
long emuru_namespace_open(emuru_namespace ns, const char *path, unsigned flags, emuru_file *out);
long emuru_namespace_list(emuru_namespace ns, const char *path, emuru_entry *entries, int capacity);
long emuru_namespace_create_directory(emuru_namespace ns, const char *path);
long emuru_namespace_is_directory(emuru_namespace ns, const char *path);
/* Removes a user-owned file or empty directory. */
long emuru_namespace_delete(emuru_namespace ns, const char *path);
/* Looks `path` up in its parent directory listing. */
long emuru_namespace_describe(emuru_namespace ns, const char *path, emuru_entry *out);

/* ---- files ---------------------------------------------------------------- */
long emuru_file_read(emuru_file file, uint64_t offset, void *buffer, size_t length);
long emuru_file_write(emuru_file file, uint64_t offset, const void *buffer, size_t length);

/* ---- pipes ---------------------------------------------------------------- */
/* Non-blocking: EMURU_EAGAIN when empty/full, EMURU_EPIPE when closed. */
/* A fresh pipe owned by the caller. The read end may be handed to a child as
 * its stdin (spawn transfers it); the write end stays with the caller. */
long emuru_pipe_create(emuru_pipe *read_end, emuru_pipe *write_end);
long emuru_pipe_read(emuru_pipe pipe, void *buffer, size_t length);
/* Sleeps until the pipe is readable (data, or its writer closed) or the
 * timeout passes (the kernel caps one wait at 50 ms). 1 = readable now,
 * 0 = woke (re-check), < 0 error. */
long emuru_pipe_wait(emuru_pipe pipe, uint64_t timeout_us);
long emuru_pipe_write(emuru_pipe pipe, const void *buffer, size_t length);

/* ---- processes ------------------------------------------------------------ */
/* Grants are explicit: each flag delegates one capability to the child. */
enum {
    EMURU_GRANT_FILES_READ = SPAWN_FS_READ,
    EMURU_GRANT_FILES_WRITE = SPAWN_FS_WRITE,
    EMURU_GRANT_LAUNCHER = SPAWN_LAUNCHER,
    EMURU_GRANT_GPU = SPAWN_GPU,
    EMURU_GRANT_INPUT = SPAWN_INPUT,
    EMURU_GRANT_ARK = SPAWN_ARK,      /* attenuated: broker requests only */
    EMURU_GRANT_TRACE = SPAWN_TRACE,  /* + kernel trace read; dropped if we lack it */
    EMURU_GRANT_LEASE = SPAWN_LEASE,  /* + our live ark elevation lease, if any */
    EMURU_GRANT_NETWORK = SPAWN_NET,  /* open connections; dropped if we lack it */
    EMURU_GRANT_TOPICS = SPAWN_TOPICS, /* find and open topics; dropped if we lack it */
};
long emuru_process_spawn(const char *path, const char *arguments, unsigned grants,
                         emuru_pipe input, emuru_process *out);
long emuru_process_wait(uint64_t pid);
long emuru_process_reap(uint64_t pid);
/* Terminates the process named by a process-control capability. */
long emuru_process_terminate(const emuru_process *process);
/* The ark broker is declared in <emuru/ark.h>. */

/* ---- any object ----------------------------------------------------------- */
void emuru_object_close(uint64_t token);

/* ---- memory, time, system ------------------------------------------------- */
/* Fills `buffer` (at most 256 bytes); returns the count. */
long emuru_random(void *buffer, size_t length);
void *emuru_memory_map(size_t bytes);
long emuru_memory_unmap(void *address);
uint64_t emuru_time_us(void);
uint64_t emuru_wall_seconds(void);
void emuru_sleep_us(uint64_t microseconds);
void emuru_yield(void);
long emuru_system_query(emuru_system_info *info);
long emuru_system_processes(emuru_process_info *list, int capacity);
/* Hardware inventory and kernel trace (read-only, bare-metal introspection). */
long emuru_system_pci(emuru_pci_info *list, int capacity);
long emuru_system_cpu(emuru_cpu_info *info);
long emuru_system_storage(emuru_storage_info *info);
long emuru_system_trace(int cpu, emuru_trace_record *records, int capacity);
/* Writes one diagnostic line to the system log (serial console). */
void emuru_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
