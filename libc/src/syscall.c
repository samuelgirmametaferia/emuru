#include <emuru/bootstrap.h>
#include <emuru/object.h>
#include <emuru/ark.h>
#include <string.h>

/* A system call preserves no vector registers. */
#define SYSCALL_CLOBBERS "rcx", "r11", "memory", \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
    "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"

long emuru_syscall(uint64_t number, uint64_t capability, uint64_t operation,
                   uint64_t rights, const void *buffer, uint64_t length,
                   uint64_t principal) {
    register uint64_t r10 __asm__("r10") = (uint64_t)buffer;
    register uint64_t r8 __asm__("r8") = length;
    register uint64_t r9 __asm__("r9") = principal;
    register uint64_t rax __asm__("rax") = number;
    __asm__ volatile("syscall" : "+a"(rax), "+r"(r10), "+r"(r8), "+r"(r9)
                     : "D"(capability), "S"(operation), "d"(rights)
                     : SYSCALL_CLOBBERS);
    return (long)rax;
}

long emuru_call(uint64_t number, uint64_t operation, uint64_t argument,
                const void *buffer, uint64_t length) {
    register uint64_t r10 __asm__("r10") = (uint64_t)buffer;
    register uint64_t r8 __asm__("r8") = length;
    register uint64_t r9 __asm__("r9") = 0;
    register uint64_t rax __asm__("rax") = number;
    uint64_t rdx = 0;
    __asm__ volatile("syscall" : "+a"(rax), "+r"(r10), "+r"(r8), "+r"(r9), "+d"(rdx)
                     : "D"(operation), "S"(argument)
                     : SYSCALL_CLOBBERS);
    return (long)rax;
}

__attribute__((noreturn)) void emuru_exit(int status) {
    emuru_syscall(SYS_EXIT, (uint64_t)(unsigned)status, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("ud2");
}

static uint64_t principal(void) { return emuru_env()->principal; }

/* ---- namespaces ---------------------------------------------------------- */
emuru_namespace emuru_root_namespace(void) {
    emuru_namespace ns = { emuru_env()->filesystem };
    return ns;
}

long emuru_namespace_open(emuru_namespace ns, const char *path, unsigned flags, emuru_file *out) {
    emuru_file_open_request request;
    memset(&request, 0, sizeof(request));
    size_t length = strlen(path);
    if (!ns.token || !length || length > sizeof(request.path)) return EMURU_EINVAL;
    request.version = 1;
    request.flags = (uint16_t)flags;
    request.path_length = (uint16_t)length;
    memcpy(request.path, path, length);
    long result = emuru_syscall(SYS_FILE, ns.token, FS_OPEN_OP, ROOT_OPEN_RIGHT,
                                &request, sizeof(request), principal());
    if (result < 0) return result;
    out->token = request.file_capability;
    return EMURU_OK;
}

static long namespace_call(emuru_namespace ns, const char *path, uint64_t operation,
                           uint64_t right, void *output, size_t output_bytes) {
    emuru_namespace_request request;
    memset(&request, 0, sizeof(request));
    size_t length = strlen(path);
    if (!ns.token || !length || length > sizeof(request.path)) return EMURU_EINVAL;
    request.version = 1;
    request.path_length = (uint16_t)length;
    memcpy(request.path, path, length);
    request.output = (uint64_t)output;
    request.output_bytes = output_bytes;
    return emuru_syscall(SYS_FILE, ns.token, operation, right, &request, sizeof(request), principal());
}

long emuru_namespace_list(emuru_namespace ns, const char *path, emuru_entry *entries, int capacity) {
    static emuru_directory_record records[256];
    if (capacity > 256) capacity = 256;
    if (capacity <= 0) return EMURU_EINVAL;
    long bytes = namespace_call(ns, path, FS_LIST_OP, ROOT_LIST_RIGHT, records,
                                (size_t)capacity * sizeof(records[0]));
    if (bytes < 0) return bytes;
    long count = bytes / (long)sizeof(records[0]);
    for (long i = 0; i < count; ++i) {
        size_t n = records[i].name_length < 127 ? records[i].name_length : 127;
        memcpy(entries[i].name, records[i].name, n);
        entries[i].name[n] = 0;
        entries[i].kind = records[i].kind;
        entries[i].size = records[i].size;
    }
    return count;
}

long emuru_namespace_create_directory(emuru_namespace ns, const char *path) {
    return namespace_call(ns, path, FS_MKDIR_OP, ROOT_CREATE_RIGHT, 0, 0);
}

long emuru_namespace_delete(emuru_namespace ns, const char *path) {
    return namespace_call(ns, path, FS_DELETE_OP, ROOT_CREATE_RIGHT, 0, 0);
}

long emuru_namespace_is_directory(emuru_namespace ns, const char *path) {
    if (!strcmp(path, "/")) return 1;
    return namespace_call(ns, path, FS_IS_DIR_OP, ROOT_LIST_RIGHT, 0, 0);
}

long emuru_namespace_describe(emuru_namespace ns, const char *path, emuru_entry *out) {
    char parent[128];
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return EMURU_EINVAL;
    size_t n = (size_t)(slash - path);
    if (n >= sizeof(parent)) return EMURU_EINVAL;
    if (n == 0) { parent[0] = '/'; parent[1] = 0; }
    else { memcpy(parent, path, n); parent[n] = 0; }
    static emuru_entry entries[256];
    long count = emuru_namespace_list(ns, parent, entries, 256);
    if (count < 0) return count;
    for (long i = 0; i < count; ++i)
        if (!strcmp(entries[i].name, slash + 1)) { *out = entries[i]; return EMURU_OK; }
    return EMURU_ENOENT;
}

/* ---- files ------------------------------------------------------------- */
static long file_io(emuru_file file, uint64_t operation, uint64_t right, uint64_t offset,
                    const void *buffer, size_t length) {
    emuru_file_io_request request;
    memset(&request, 0, sizeof(request));
    request.version = 1;
    request.offset = offset;
    request.buffer = (uint64_t)buffer;
    request.length = length;
    return emuru_syscall(SYS_FILE, file.token, operation, right, &request, sizeof(request), principal());
}

/* The kernel bounds one transfer at 128 KiB; larger requests are split. */
#define FILE_CHUNK (128u * 1024u)

long emuru_file_read(emuru_file file, uint64_t offset, void *buffer, size_t length) {
    size_t done = 0;
    while (done < length) {
        size_t chunk = length - done < FILE_CHUNK ? length - done : FILE_CHUNK;
        long r = file_io(file, FS_READ_OP, FILE_READ_RIGHT, offset + done, (char *)buffer + done, chunk);
        if (r < 0) return done ? (long)done : r;
        done += (size_t)r;
        if ((size_t)r < chunk) break;
    }
    return (long)done;
}

long emuru_file_write(emuru_file file, uint64_t offset, const void *buffer, size_t length) {
    size_t done = 0;
    while (done < length) {
        size_t chunk = length - done < FILE_CHUNK ? length - done : FILE_CHUNK;
        long r = file_io(file, FS_WRITE_OP, FILE_WRITE_RIGHT, offset + done, (const char *)buffer + done, chunk);
        if (r < 0) return done ? (long)done : r;
        done += (size_t)r;
        if ((size_t)r < chunk) break;
    }
    return (long)done;
}

/* ---- pipes ------------------------------------------------------------- */
long emuru_pipe_read(emuru_pipe pipe, void *buffer, size_t length) {
    if (length > 4096) length = 4096;
    return emuru_syscall(SYS_PIPE, pipe.token, PIPE_READ_OP, PIPE_READ_RIGHT, buffer, length, principal());
}

long emuru_pipe_wait(emuru_pipe pipe, uint64_t timeout_us) {
    return emuru_syscall(SYS_PIPE, pipe.token, PIPE_WAIT_OP, PIPE_READ_RIGHT, 0, (size_t)timeout_us, principal());
}

long emuru_pipe_write(emuru_pipe pipe, const void *buffer, size_t length) {
    if (length > 4096) length = 4096;
    return emuru_syscall(SYS_PIPE, pipe.token, PIPE_WRITE_OP, PIPE_WRITE_RIGHT, buffer, length, principal());
}

void emuru_object_close(uint64_t token) {
    if (token) emuru_syscall(SYS_CAP_CLOSE, token, 1, 0, 0, 0, principal());
}

/* ---- processes --------------------------------------------------------- */
long emuru_pipe_create(emuru_pipe *read_end, emuru_pipe *write_end) {
    const emuru_environment *env = emuru_env();
    if (!env->launcher) return EMURU_EPERM;
    uint64_t tokens[2] = { 0, 0 };
    long r = emuru_syscall(SYS_PROCESS, env->launcher, PROCESS_PIPE_OP, PROCESS_SPAWN_RIGHT,
                           tokens, sizeof(tokens), env->principal);
    if (r < 0) return r;
    read_end->token = tokens[0];
    write_end->token = tokens[1];
    return EMURU_OK;
}

char **emuru_environ(void);

/* Arguments, NUL, then every NAME=VALUE: the child's crt0 rebuilds argv and
 * its environment (including PWD) from this block. */
static size_t pack_ext(char *ext, size_t capacity, const char *arguments) {
    size_t used = 0, n = arguments ? strlen(arguments) : 0;
    if (n + 2 > capacity) return 0;
    memcpy(ext, arguments ? arguments : "", n);
    ext[n] = 0;
    used = n + 1;
    for (char **e = emuru_environ(); e && *e; ++e) {
        size_t len = strlen(*e) + 1;
        if (used + len + 1 > capacity) break;
        memcpy(ext + used, *e, len);
        used += len;
    }
    ext[used++] = 0;
    return used;
}

long emuru_process_spawn(const char *path, const char *arguments, unsigned grants,
                         emuru_pipe input, emuru_process *out) {
    const emuru_environment *env = emuru_env();
    if (!env->launcher) return EMURU_EPERM;
    static emuru_spawn_request request;
    memset(&request, 0, sizeof(request));
    size_t path_length = strlen(path);
    if (!path_length || path_length > sizeof(request.path)) return EMURU_EINVAL;
    size_t ext = pack_ext(request.ext, sizeof(request.ext), arguments);
    if (!ext) return EMURU_EINVAL;
    request.version = 3;
    request.ext_length = (uint16_t)ext;
    request.flags = (uint16_t)(grants | SPAWN_CONSOLE);
    request.path_length = (uint16_t)path_length;
    memcpy(request.path, path, path_length);
    if (input.token) { request.flags |= SPAWN_STDIN_PIPE; request.stdin_capability = input.token; }
    if (request.flags & (SPAWN_FS_READ | SPAWN_FS_WRITE)) {
        request.flags |= SPAWN_FS_READ;
        request.filesystem_capability = env->filesystem;
    }
    if (request.flags & SPAWN_GPU) request.gpu_capability = env->gpu;
    if (request.flags & SPAWN_INPUT) request.input_capability = env->input;
    /* A right we do not hold cannot be handed on: drop it. */
    if (request.flags & SPAWN_NET) {
        if (env->network) request.network_capability = env->network;
        else request.flags &= (uint16_t)~SPAWN_NET;
    }
    if (request.flags & SPAWN_TOPICS) {
        if (env->topics) request.topic_capability = env->topics;
        else request.flags &= (uint16_t)~SPAWN_TOPICS;
    }
    if (request.flags & SPAWN_ARK) {
        if (!env->ark) request.flags &= (uint16_t)~(SPAWN_ARK | SPAWN_TRACE);
        else request.ark_capability = env->ark;
    } else {
        request.flags &= (uint16_t)~SPAWN_TRACE;
    }
    long result = emuru_syscall(SYS_PROCESS, env->launcher, PROCESS_SPAWN_OP, PROCESS_SPAWN_RIGHT,
                                &request, sizeof(request), env->principal);
    if (result == EMURU_EPERM && (request.flags & SPAWN_TRACE)) {
        /* We were not given trace-read, so we cannot hand it on: attenuate. */
        request.flags &= (uint16_t)~SPAWN_TRACE;
        result = emuru_syscall(SYS_PROCESS, env->launcher, PROCESS_SPAWN_OP, PROCESS_SPAWN_RIGHT,
                               &request, sizeof(request), env->principal);
    }
    if (result < 0) return result;
    out->pid = request.pid;
    out->output.token = request.stdout_capability;
    out->control = request.control_capability;
    return EMURU_OK;
}

static long process_call(uint64_t operation, uint64_t pid) {
    const emuru_environment *env = emuru_env();
    static emuru_spawn_request request;
    memset(&request, 0, sizeof(request));
    request.version = 3;
    request.pid = pid;
    return emuru_syscall(SYS_PROCESS, env->launcher, operation, PROCESS_WAIT_RIGHT,
                         &request, sizeof(request), env->principal);
}

long emuru_process_wait(uint64_t pid) { return process_call(PROCESS_WAIT_OP, pid); }
long emuru_process_reap(uint64_t pid) { return process_call(PROCESS_REAP_OP, pid); }
long emuru_process_terminate(const emuru_process *process) {
    if (!process->control) return EMURU_EPERM;
    static emuru_spawn_request request;
    memset(&request, 0, sizeof(request));
    request.version = 3;
    return emuru_syscall(SYS_PROCESS, process->control, PROCESS_KILL_OP,
                         PROCESS_CONTROL_TERMINATE_RIGHT, &request, sizeof(request), principal());
}

long emuru_ark_call(unsigned op, uint64_t arg, const char *a, const void *b, size_t b_len,
                    const char *c, char *reply, size_t capacity) {
    const emuru_environment *env = emuru_env();
    if (!env->ark) return EMURU_EPERM;
    static unsigned char buffer[8192];
    size_t la = a ? strlen(a) : 0, lc = c ? strlen(c) : 0;
    if (24 + la + b_len + lc > sizeof(buffer) || la > 0xffff || b_len > 0xffff || lc > 0xffff)
        return EMURU_EINVAL;
    memset(buffer, 0, sizeof(buffer));
    buffer[0] = 2;                                   /* version */
    buffer[2] = (unsigned char)op; buffer[3] = (unsigned char)(op >> 8);
    for (int i = 0; i < 8; ++i) buffer[8 + i] = (unsigned char)(arg >> (i * 8));
    buffer[16] = (unsigned char)la; buffer[17] = (unsigned char)(la >> 8);
    buffer[18] = (unsigned char)b_len; buffer[19] = (unsigned char)(b_len >> 8);
    buffer[20] = (unsigned char)lc; buffer[21] = (unsigned char)(lc >> 8);
    if (la) memcpy(buffer + 24, a, la);
    if (b_len) memcpy(buffer + 24 + la, b, b_len);
    if (lc) memcpy(buffer + 24 + la + b_len, c, lc);
    long r = emuru_syscall(SYS_ARK, env->ark, 1, 1, buffer, sizeof(buffer), env->principal);
    /* Secrets travel in b and c; do not leave them in our memory. */
    size_t text = (size_t)buffer[4] | (size_t)buffer[5] << 8 | (size_t)buffer[6] << 16;
    if (text > sizeof(buffer) - 8) text = 0;
    if (reply && capacity) {
        size_t n = text < capacity ? text : capacity - 1;
        memcpy(reply, buffer + 8, n);
        reply[n] = 0;
    }
    memset(buffer, 0, sizeof(buffer));
    return r;
}

/* ---- memory / time / system -------------------------------------------- */
void *emuru_memory_map(size_t bytes) {
    long result = emuru_call(SYS_MEMORY, MEMORY_MAP, bytes, 0, 0);
    return result < 0 ? 0 : (void *)result;
}
long emuru_memory_unmap(void *address) {
    return emuru_call(SYS_MEMORY, MEMORY_UNMAP, (uint64_t)address, 0, 0);
}
uint64_t emuru_time_us(void) { return (uint64_t)emuru_call(SYS_TIME, TIME_NOW_US, 0, 0, 0); }
uint64_t emuru_wall_seconds(void) { return (uint64_t)emuru_call(SYS_TIME, TIME_UNIX, 0, 0, 0); }
void emuru_sleep_us(uint64_t microseconds) {
    uint64_t deadline = emuru_time_us() + microseconds;
    for (;;) {
        uint64_t now = emuru_time_us();
        if (now >= deadline) return;
        emuru_call(SYS_TIME, TIME_SLEEP_US, deadline - now, 0, 0);
    }
}
void emuru_yield(void) { emuru_call(SYS_TIME, TIME_YIELD, 0, 0, 0); }
long emuru_system_query(emuru_system_info *info) {
    return emuru_call(SYS_SYSTEM, SYSTEM_INFO, 0, info, sizeof(*info));
}
long emuru_system_pci(emuru_pci_info *list, int capacity) {
    return emuru_call(SYS_SYSTEM, SYSTEM_PCI, 0, list, (uint64_t)capacity * sizeof(*list));
}
long emuru_system_cpu(emuru_cpu_info *info) {
    return emuru_call(SYS_SYSTEM, SYSTEM_CPU, 0, info, sizeof(*info));
}
long emuru_system_trace(int cpu, emuru_trace_record *records, int capacity) {
    return emuru_call(SYS_SYSTEM, SYSTEM_TRACE, (uint64_t)cpu, records, (uint64_t)capacity * sizeof(*records));
}
long emuru_system_storage(emuru_storage_info *info) {
    return emuru_call(SYS_SYSTEM, SYSTEM_STORAGE, 0, info, sizeof(*info));
}
long emuru_system_processes(emuru_process_info *list, int capacity) {
    return emuru_call(SYS_SYSTEM, SYSTEM_PROCESSES, 0, list, (uint64_t)capacity * sizeof(*list));
}

#include <stdarg.h>
#include <stdio.h>
void emuru_log(const char *format, ...) {
    char line[240];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
    emuru_call(SYS_SYSTEM, SYSTEM_LOG, 0, line, (uint64_t)n);
}

long emuru_random(void *buffer, size_t length) { return emuru_call(SYS_SYSTEM, SYSTEM_RANDOM, 0, buffer, length); }
