/* File descriptors over Emuru file objects: open/read/write/lseek/close and
 * friends, for programs (and compilers) written against them. A descriptor
 * is a file capability plus an offset; 0, 1 and 2 are the standard streams.
 * Relative paths resolve against $PWD. No fork/exec: Emuru spawns with
 * capabilities (see emuru_process_spawn). */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>

#define MAX_FDS 64
typedef struct { int used, append; uint64_t token, offset; char path[160]; } descriptor;
static descriptor fds[MAX_FDS];

/* Absolute and normalised: collapses //, . and .. */
static void resolve(const char *path, char *out, size_t size) {
    char joined[512];
    if (path[0] == '/') snprintf(joined, sizeof(joined), "%s", path);
    else {
        const char *cwd = getenv("PWD");
        snprintf(joined, sizeof(joined), "%s/%s", cwd && cwd[0] == '/' ? cwd : "/", path);
    }
    size_t n = 0;
    out[0] = 0;
    for (char *seg = strtok(joined, "/"); seg; seg = strtok(0, "/")) {
        if (!strcmp(seg, ".")) continue;
        if (!strcmp(seg, "..")) { while (n && out[n - 1] != '/') n--; if (n) n--; out[n] = 0; continue; }
        size_t len = strlen(seg);
        if (n + len + 2 >= size) break;
        out[n++] = '/';
        memcpy(out + n, seg, len);
        n += len;
        out[n] = 0;
    }
    if (!n) snprintf(out, size, "/");
}

char *realpath(const char *path, char *resolved) {
    char *out = resolved ? resolved : malloc(512);
    if (!out) return 0;
    resolve(path, out, 512);
    return out;
}

int open(const char *path, int flags, ...) {
    char full[160];
    resolve(path, full, sizeof(full));
    unsigned mode = 0;
    int access_mode = flags & O_ACCMODE;
    if (access_mode == O_RDONLY || access_mode == O_RDWR) mode |= EMURU_OPEN_READ;
    if (access_mode == O_WRONLY || access_mode == O_RDWR) mode |= EMURU_OPEN_WRITE;
    if (flags & O_CREAT) mode |= EMURU_OPEN_CREATE;
    if (flags & O_TRUNC) mode |= EMURU_OPEN_TRUNCATE;
    emuru_namespace root = emuru_root_namespace();
    if (flags & O_EXCL) {
        emuru_entry e;
        if (emuru_namespace_describe(root, full, &e) == EMURU_OK) { errno = EEXIST; return -1; }
    }
    if (emuru_namespace_is_directory(root, full) == 1 && (mode & EMURU_OPEN_WRITE)) { errno = EISDIR; return -1; }
    int fd = 3;
    while (fd < MAX_FDS && fds[fd].used) fd++;
    if (fd == MAX_FDS) { errno = EMFILE; return -1; }
    emuru_file file;
    if (emuru_namespace_open(root, full, mode ? mode : EMURU_OPEN_READ, &file) < 0) { errno = ENOENT; return -1; }
    fds[fd] = (descriptor){ 1, (flags & O_APPEND) != 0, file.token, 0, "" };
    snprintf(fds[fd].path, sizeof(fds[fd].path), "%s", full);
    return fd;
}

int creat(const char *path, mode_t mode) { (void)mode; return open(path, O_WRONLY | O_CREAT | O_TRUNC); }

static descriptor *get(int fd) {
    if (fd < 3 || fd >= MAX_FDS || !fds[fd].used) { errno = EBADF; return 0; }
    return &fds[fd];
}

static uint64_t size_of(descriptor *d) {
    emuru_entry e;
    return emuru_namespace_describe(emuru_root_namespace(), d->path, &e) == EMURU_OK ? e.size : d->offset;
}

ssize_t read(int fd, void *buffer, size_t count) {
    if (fd == 0) return (ssize_t)fread(buffer, 1, count, stdin);
    descriptor *d = get(fd);
    if (!d) return -1;
    size_t done = 0;
    while (done < count) {
        long r = emuru_file_read((emuru_file){ d->token }, d->offset, (char *)buffer + done, count - done);
        if (r < 0) { if (!done) { errno = EIO; return -1; } break; }
        if (r == 0) break;
        d->offset += (uint64_t)r;
        done += (size_t)r;
    }
    return (ssize_t)done;
}

ssize_t write(int fd, const void *buffer, size_t count) {
    if (fd == 1 || fd == 2) {
        FILE *s = fd == 1 ? stdout : stderr;
        size_t n = fwrite(buffer, 1, count, s);
        fflush(s);
        return (ssize_t)n;
    }
    descriptor *d = get(fd);
    if (!d) return -1;
    if (d->append) d->offset = size_of(d);
    size_t done = 0;
    while (done < count) {
        long r = emuru_file_write((emuru_file){ d->token }, d->offset, (const char *)buffer + done, count - done);
        if (r <= 0) { if (!done) { errno = EIO; return -1; } break; }
        d->offset += (uint64_t)r;
        done += (size_t)r;
    }
    return (ssize_t)done;
}

off_t lseek(int fd, off_t offset, int whence) {
    descriptor *d = get(fd);
    if (!d) return -1;
    long base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (long)d->offset : (long)size_of(d);
    if (base + offset < 0) { errno = EINVAL; return -1; }
    d->offset = (uint64_t)(base + offset);
    return (off_t)d->offset;
}

int close(int fd) {
    if (fd >= 0 && fd < 3) return 0;
    descriptor *d = get(fd);
    if (!d) return -1;
    emuru_object_close(d->token);
    d->used = 0;
    return 0;
}

/* For fdopen: the stream takes over the descriptor's file object. */
int __emuru_fd_take(int fd, uint64_t *token, uint64_t *offset, int *append) {
    descriptor *d = get(fd);
    if (!d) return -1;
    *token = d->token;
    *offset = d->offset;
    *append = d->append;
    d->used = 0;
    return 0;
}

int unlink(const char *path) {
    char full[160];
    resolve(path, full, sizeof(full));
    if (emuru_namespace_delete(emuru_root_namespace(), full) < 0) { errno = ENOENT; return -1; }
    return 0;
}
int rmdir(const char *path) { return unlink(path); }

int stat(const char *path, struct stat *out) {
    char full[160];
    resolve(path, full, sizeof(full));
    emuru_namespace root = emuru_root_namespace();
    memset(out, 0, sizeof(*out));
    if (!strcmp(full, "/") || emuru_namespace_is_directory(root, full) == 1) { out->st_mode = S_IFDIR | 0755; out->st_nlink = 1; return 0; }
    emuru_entry e;
    if (emuru_namespace_describe(root, full, &e) != EMURU_OK) { errno = ENOENT; return -1; }
    out->st_mode = S_IFREG | 0644;
    out->st_size = (off_t)e.size;
    out->st_nlink = 1;
    return 0;
}

int fstat(int fd, struct stat *out) {
    if (fd >= 0 && fd < 3) { memset(out, 0, sizeof(*out)); out->st_mode = 0020000; return 0; }
    descriptor *d = get(fd);
    if (!d) return -1;
    return stat(d->path, out);
}

int access(const char *path, int mode) { struct stat s; (void)mode; return stat(path, &s); }
int mkdir(const char *path, mode_t mode) {
    char full[160];
    (void)mode;
    resolve(path, full, sizeof(full));
    if (emuru_namespace_create_directory(emuru_root_namespace(), full) < 0) { errno = EEXIST; return -1; }
    return 0;
}
int chmod(const char *path, mode_t mode) { (void)mode; struct stat s; return stat(path, &s); }

char *getcwd(char *buffer, size_t size) {
    const char *cwd = getenv("PWD");
    if (!cwd || cwd[0] != '/') cwd = "/";
    if (strlen(cwd) + 1 > size) { errno = ERANGE; return 0; }
    strcpy(buffer, cwd);
    return buffer;
}
int chdir(const char *path) {
    char full[160];
    resolve(path, full, sizeof(full));
    if (strcmp(full, "/") && emuru_namespace_is_directory(emuru_root_namespace(), full) != 1) { errno = ENOTDIR; return -1; }
    return emuru_setenv("PWD", full);
}
int isatty(int fd) { const char *t = getenv("EMURU_TTY"); return fd < 3 && t && t[0] == '1'; }
pid_t getpid(void) { return (pid_t)emuru_env()->pid; }
unsigned sleep(unsigned seconds) { emuru_sleep_us((uint64_t)seconds * 1000000); return 0; }
int usleep(unsigned microseconds) { emuru_sleep_us(microseconds); return 0; }
int execvp(const char *file, char *const argv[]) { (void)file; (void)argv; errno = ENOSYS; return -1; }

int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    uint64_t now = emuru_wall_seconds();
    tv->tv_sec = (time_t)now;
    tv->tv_usec = (suseconds_t)(emuru_time_us() % 1000000);
    return 0;
}

long double ldexpl(long double x, int exponent) {
    while (exponent > 0) { x *= 2.0L; --exponent; }
    while (exponent < 0) { x *= 0.5L; ++exponent; }
    return x;
}
