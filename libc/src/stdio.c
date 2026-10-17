/* ISO C stdio over Emuru objects. A stream wraps one object (a file handle
 * with an explicit offset, a pipe endpoint, the console, or memory); there is
 * no descriptor table underneath. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <emuru/bootstrap.h>
#include <emuru/object.h>

enum { S_NULL, S_FILE, S_PIPE_IN, S_PIPE_OUT, S_CONSOLE, S_MEMORY };

struct emuru_file {
    int kind;
    uint64_t token;
    uint64_t offset;      /* object offset of the next unbuffered byte */
    int readable, writable, append, owns_token;
    int mode;
    unsigned char *buffer;
    size_t capacity;
    size_t read_pos, read_len;   /* read buffer window */
    size_t write_len;            /* pending output bytes */
    int eof, error, unget;
    char *memory;
    size_t memory_size, memory_pos;
    unsigned char inline_buffer[BUFSIZ];
};

static FILE standard[3];
FILE *stdin = &standard[0], *stdout = &standard[1], *stderr = &standard[2];

/* ---- object I/O ----------------------------------------------------------*/
static long console_write(const void *data, size_t length) {
    const emuru_environment *env = emuru_env();
    if (length > 4096) length = 4096;
    return emuru_syscall(SYS_CONSOLE_WRITE, env->console, 1, 1, data, length, env->principal);
}

static long object_write(FILE *f, const unsigned char *data, size_t length) {
    size_t done = 0;
    while (done < length) {
        long r;
        switch (f->kind) {
        case S_FILE: r = emuru_file_write((emuru_file){f->token}, f->offset, data + done, length - done); break;
        case S_PIPE_OUT: {
            r = emuru_pipe_write((emuru_pipe){f->token}, data + done, length - done);
            if (r == EMURU_EAGAIN) { emuru_sleep_us(1000); continue; }
            break;
        }
        case S_CONSOLE: r = console_write(data + done, length - done); break;
        case S_MEMORY: {
            size_t room = f->memory_pos < f->memory_size ? f->memory_size - f->memory_pos : 0;
            size_t n = length - done < room ? length - done : room;
            memcpy(f->memory + f->memory_pos, data + done, n);
            f->memory_pos += n;
            return (long)(done + n);
        }
        default: return (long)length;
        }
        if (r <= 0) { f->error = 1; errno = r == EMURU_EPIPE ? EPIPE : EIO; return done ? (long)done : -1; }
        done += (size_t)r;
        if (f->kind == S_FILE) f->offset += (uint64_t)r;
    }
    return (long)done;
}

static long object_read(FILE *f, unsigned char *data, size_t length) {
    for (;;) {
        long r;
        switch (f->kind) {
        case S_FILE: r = emuru_file_read((emuru_file){f->token}, f->offset, data, length); break;
        case S_PIPE_IN:
            r = emuru_pipe_read((emuru_pipe){f->token}, data, length);
            if (r == EMURU_EAGAIN) { emuru_sleep_us(2000); continue; }
            if (r == EMURU_EPIPE) r = 0;
            break;
        case S_MEMORY: {
            size_t room = f->memory_pos < f->memory_size ? f->memory_size - f->memory_pos : 0;
            size_t n = length < room ? length : room;
            memcpy(data, f->memory + f->memory_pos, n);
            f->memory_pos += n;
            return (long)n;
        }
        default: return 0;
        }
        if (r < 0) { f->error = 1; errno = EIO; return -1; }
        if (f->kind == S_FILE) f->offset += (uint64_t)r;
        return r;
    }
}

static void stream_init(FILE *f, int kind, uint64_t token, int readable, int writable) {
    memset(f, 0, sizeof(*f) - BUFSIZ);
    f->kind = kind;
    f->token = token;
    f->readable = readable;
    f->writable = writable;
    f->unget = EOF;
    f->buffer = f->inline_buffer;
    f->capacity = BUFSIZ;
    f->mode = _IOFBF;
}

void __env_init(void);
void __libc_init(void) {
    const emuru_environment *env = emuru_env();
    if (env->stdin_pipe) stream_init(stdin, S_PIPE_IN, env->stdin_pipe, 1, 0);
    else stream_init(stdin, S_NULL, 0, 1, 0);
    if (env->stdout_pipe) stream_init(stdout, S_PIPE_OUT, env->stdout_pipe, 0, 1);
    else stream_init(stdout, S_CONSOLE, 0, 0, 1);
    *stderr = *stdout;
    stderr->buffer = stderr->inline_buffer;
    stderr->mode = _IONBF;
    __env_init();
    /* Line buffering is for people watching a terminal. When the shell says
     * output goes to a file, pipe or $() (EMURU_TTY=0), fill whole buffers:
     * one write per 4 KB instead of one per line. */
    const char *tty = getenv("EMURU_TTY");
    stdout->mode = tty && tty[0] == '0' ? _IOFBF : _IOLBF;
}

void __libc_fini(void) {
    fflush(stdout);
    fflush(stderr);
}

/* ---- buffering -----------------------------------------------------------*/
int fflush(FILE *f) {
    if (!f) { fflush(stdout); fflush(stderr); return 0; }
    if (f->write_len) {
        size_t pending = f->write_len;
        f->write_len = 0;
        if (object_write(f, f->buffer, pending) < (long)pending) return EOF;
    }
    if (f->read_len > f->read_pos && f->kind == S_FILE) {
        f->offset -= f->read_len - f->read_pos; /* give back read-ahead */
    }
    f->read_pos = f->read_len = 0;
    return 0;
}

static int refill(FILE *f) {
    if (f->write_len) fflush(f);
    if (f->eof) return 0;
    long r = object_read(f, f->buffer, f->mode == _IONBF ? 1 : f->capacity);
    if (r <= 0) { if (r == 0) f->eof = 1; return 0; }
    f->read_pos = 0;
    f->read_len = (size_t)r;
    return 1;
}

int fgetc(FILE *f) {
    if (!f->readable) { f->error = 1; return EOF; }
    if (f->unget != EOF) { int c = f->unget; f->unget = EOF; return c; }
    if (f->read_pos >= f->read_len && !refill(f)) return EOF;
    return f->buffer[f->read_pos++];
}
int getc(FILE *f) { return fgetc(f); }
int getchar(void) { return fgetc(stdin); }
int ungetc(int c, FILE *f) { if (c == EOF) return EOF; f->unget = (unsigned char)c; f->eof = 0; return c; }

int fputc(int c, FILE *f) {
    unsigned char ch = (unsigned char)c;
    if (!f->writable) { f->error = 1; return EOF; }
    if (f->read_len) fflush(f);
    if (f->mode == _IONBF) return object_write(f, &ch, 1) == 1 ? ch : EOF;
    f->buffer[f->write_len++] = ch;
    if (f->write_len == f->capacity || (f->mode == _IOLBF && ch == '\n')) {
        if (fflush(f)) return EOF;
    }
    return ch;
}
int putc(int c, FILE *f) { return fputc(c, f); }
int putchar(int c) { return fputc(c, stdout); }

size_t fwrite(const void *data, size_t size, size_t count, FILE *f) {
    size_t total = size * count;
    if (!total) return 0;
    if (!f->writable) { f->error = 1; return 0; }
    const unsigned char *p = data;
    if (f->mode == _IOFBF && total >= f->capacity) {
        if (fflush(f)) return 0;
        long r = object_write(f, p, total);
        return r < 0 ? 0 : (size_t)r / size;
    }
    for (size_t i = 0; i < total; ++i) if (fputc(p[i], f) == EOF) return i / size;
    return count;
}

size_t fread(void *data, size_t size, size_t count, FILE *f) {
    size_t total = size * count, done = 0;
    unsigned char *p = data;
    while (done < total) {
        if (f->unget != EOF) { p[done++] = (unsigned char)f->unget; f->unget = EOF; continue; }
        if (f->read_pos < f->read_len) {
            size_t n = f->read_len - f->read_pos;
            if (n > total - done) n = total - done;
            memcpy(p + done, f->buffer + f->read_pos, n);
            f->read_pos += n;
            done += n;
            continue;
        }
        if (total - done >= f->capacity) {
            long r = object_read(f, p + done, total - done);
            if (r <= 0) { if (!r) f->eof = 1; break; }
            done += (size_t)r;
            continue;
        }
        if (!refill(f)) break;
    }
    return size ? done / size : 0;
}

char *fgets(char *s, int size, FILE *f) {
    if (size <= 0) return 0;
    int i = 0;
    while (i < size - 1) {
        int c = fgetc(f);
        if (c == EOF) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    if (!i) return 0;
    s[i] = 0;
    return s;
}

int fputs(const char *s, FILE *f) { size_t n = strlen(s); return fwrite(s, 1, n, f) == n ? (int)n : EOF; }
int puts(const char *s) { return fputs(s, stdout) == EOF || fputc('\n', stdout) == EOF ? EOF : 0; }

long emuru_read_line(char **line, size_t *capacity, FILE *f) {
    size_t n = 0;
    if (!*line || !*capacity) { *capacity = 128; *line = malloc(*capacity); if (!*line) return -1; }
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) break;
        if (n + 2 > *capacity) {
            char *grown = realloc(*line, *capacity * 2);
            if (!grown) return -1;
            *line = grown; *capacity *= 2;
        }
        (*line)[n++] = (char)c;
        if (c == '\n') break;
    }
    if (!n) return -1;
    (*line)[n] = 0;
    return (long)n;
}

/* ---- open / close / seek -------------------------------------------------*/
static void absolute_path(const char *path, char *out, size_t size) {
    if (path[0] == '/') { emuru_strlcpy(out, path, size); return; }
    const char *pwd = getenv("PWD");
    snprintf(out, size, "%s/%s", pwd && *pwd ? pwd : "/home/system", path);
}

FILE *fopen(const char *path, const char *mode) {
    unsigned flags = 0;
    int readable = 0, writable = 0, append = 0;
    switch (mode[0]) {
    case 'r': flags = EMURU_OPEN_READ; readable = 1; break;
    case 'w': flags = EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE; writable = 1; break;
    case 'a': flags = EMURU_OPEN_WRITE | EMURU_OPEN_CREATE; writable = 1; append = 1; break;
    default: errno = EINVAL; return 0;
    }
    if (strchr(mode, '+')) { flags |= EMURU_OPEN_READ | EMURU_OPEN_WRITE; readable = writable = 1; }
    char full[128];
    absolute_path(path, full, sizeof(full));
    emuru_namespace root = emuru_root_namespace();
    if (emuru_namespace_is_directory(root, full) == 1) { errno = EISDIR; return 0; }
    emuru_file file;
    if (emuru_namespace_open(root, full, flags, &file) < 0) { errno = ENOENT; return 0; }
    FILE *f = malloc(sizeof(FILE));
    if (!f) { emuru_object_close(file.token); errno = ENOMEM; return 0; }
    stream_init(f, S_FILE, file.token, readable, writable);
    f->owns_token = 1;
    f->append = append;
    if (append) {
        emuru_entry entry;
        if (emuru_namespace_describe(root, full, &entry) == EMURU_OK) f->offset = entry.size;
    }
    return f;
}

int __emuru_fd_take(int fd, uint64_t *token, uint64_t *offset, int *append);
FILE *fdopen(int fd, const char *mode) {
    if (fd == 0) return stdin;
    if (fd == 1) return stdout;
    if (fd == 2) return stderr;
    uint64_t token, offset;
    int append;
    if (__emuru_fd_take(fd, &token, &offset, &append) < 0) return 0;
    FILE *f = malloc(sizeof(FILE));
    if (!f) { emuru_object_close(token); errno = ENOMEM; return 0; }
    int readable = mode[0] == 'r' || strchr(mode, '+') != 0, writable = mode[0] != 'r' || strchr(mode, '+') != 0;
    stream_init(f, S_FILE, token, readable, writable);
    f->owns_token = 1;
    f->offset = offset;
    f->append = append;
    return f;
}
int fileno(FILE *stream) { return stream == stdin ? 0 : stream == stdout ? 1 : stream == stderr ? 2 : -1; }

FILE *emuru_stream_pipe(unsigned long long token, const char *mode) {
    FILE *f = malloc(sizeof(FILE));
    if (!f) return 0;
    int reading = mode[0] == 'r';
    stream_init(f, reading ? S_PIPE_IN : S_PIPE_OUT, token, reading, !reading);
    f->owns_token = 1;
    return f;
}

FILE *emuru_stream_memory(void *buffer, size_t size, const char *mode) {
    FILE *f = malloc(sizeof(FILE));
    if (!f) return 0;
    stream_init(f, S_MEMORY, 0, mode[0] == 'r' || strchr(mode, '+') != 0, mode[0] != 'r' || strchr(mode, '+') != 0);
    f->memory = buffer;
    f->memory_size = size;
    f->mode = _IONBF;
    return f;
}

FILE *freopen(const char *path, const char *mode, FILE *f) {
    FILE *fresh = fopen(path, mode);
    if (!fresh) return 0;
    fflush(f);
    if (f->owns_token) emuru_object_close(f->token);
    unsigned char *own = f->inline_buffer;
    memcpy(f, fresh, sizeof(FILE));
    f->buffer = own;
    free(fresh);
    return f;
}

int fclose(FILE *f) {
    int r = fflush(f);
    if (f->owns_token) emuru_object_close(f->token);
    if (f->buffer != f->inline_buffer) free(f->buffer);
    if (f < standard || f > standard + 2) free(f);
    return r;
}

int fseek(FILE *f, long offset, int whence) {
    if (f->kind != S_FILE && f->kind != S_MEMORY) { errno = ESPIPE; return -1; }
    fflush(f);
    f->unget = EOF;
    long base = 0;
    if (whence == SEEK_CUR) base = f->kind == S_FILE ? (long)f->offset : (long)f->memory_pos;
    else if (whence == SEEK_END) {
        if (f->kind == S_MEMORY) base = (long)f->memory_size;
        else {
            /* Find the end by reading forward; ObjectFS reports short reads at EOF. */
            unsigned char probe[4096];
            uint64_t end = f->offset;
            for (;;) {
                long r = emuru_file_read((emuru_file){f->token}, end, probe, sizeof(probe));
                if (r <= 0) break;
                end += (uint64_t)r;
                if (r < (long)sizeof(probe)) break;
            }
            base = (long)end;
        }
    }
    long target = base + offset;
    if (target < 0) { errno = EINVAL; return -1; }
    if (f->kind == S_FILE) f->offset = (uint64_t)target; else f->memory_pos = (size_t)target;
    f->eof = 0;
    return 0;
}
long ftell(FILE *f) {
    if (f->kind == S_MEMORY) return (long)f->memory_pos;
    if (f->kind != S_FILE) { errno = ESPIPE; return -1; }
    long position = (long)f->offset + (long)f->write_len - (long)(f->read_len - f->read_pos);
    return f->unget != EOF ? position - 1 : position;
}
void rewind(FILE *f) { fseek(f, 0, SEEK_SET); f->error = 0; }
int fgetpos(FILE *f, fpos_t *pos) { *pos = ftell(f); return *pos < 0 ? -1 : 0; }
int fsetpos(FILE *f, const fpos_t *pos) { return fseek(f, *pos, SEEK_SET); }
int feof(FILE *f) { return f->eof; }
int ferror(FILE *f) { return f->error; }
void clearerr(FILE *f) { f->eof = f->error = 0; }
int setvbuf(FILE *f, char *buffer, int mode, size_t size) {
    f->mode = mode;
    if (buffer && size) { f->buffer = (unsigned char *)buffer; f->capacity = size; }
    return 0;
}
void setbuf(FILE *f, char *buffer) { setvbuf(f, buffer, buffer ? _IOFBF : _IONBF, BUFSIZ); }
void perror(const char *message) {
    if (message && *message) fprintf(stderr, "%s: %s\n", message, strerror(errno));
    else fprintf(stderr, "%s\n", strerror(errno));
}
int remove(const char *path) {
    char full[128];
    absolute_path(path, full, sizeof(full));
    if (emuru_namespace_delete(emuru_root_namespace(), full) < 0) { errno = EACCES; return -1; }
    return 0;
}
int rename(const char *from, const char *to) { (void)from; (void)to; errno = ENOSYS; return -1; }
FILE *tmpfile(void) {
    static int counter;
    char path[64];
    snprintf(path, sizeof(path), "/home/system/.tmp-%lu-%d", (unsigned long)emuru_env()->pid, counter++);
    return fopen(path, "w+");
}
char *tmpnam(char *buffer) {
    static char name[L_tmpnam];
    static int counter;
    char *out = buffer ? buffer : name;
    snprintf(out, L_tmpnam, "/home/system/.t%d", counter++);
    return out;
}

/* ---- formatted output ----------------------------------------------------*/
typedef struct { char *buffer; size_t size, length; FILE *stream; } sink;

static void emit(sink *s, char c) {
    if (s->stream) fputc(c, s->stream);
    else if (s->length + 1 < s->size) s->buffer[s->length] = c;
    s->length++;
}
static void emit_n(sink *s, char c, int n) { while (n-- > 0) emit(s, c); }
static void emit_s(sink *s, const char *p, size_t n) { while (n--) emit(s, *p++); }

enum { F_LEFT = 1, F_PLUS = 2, F_SPACE = 4, F_ALT = 8, F_ZERO = 16 };

static void emit_number(sink *s, const char *digits, size_t n, const char *prefix, int width, int flags) {
    size_t prefix_len = strlen(prefix);
    int pad = width - (int)(n + prefix_len);
    if (!(flags & F_LEFT) && !(flags & F_ZERO)) emit_n(s, ' ', pad);
    emit_s(s, prefix, prefix_len);
    if (!(flags & F_LEFT) && (flags & F_ZERO)) emit_n(s, '0', pad);
    emit_s(s, digits, n);
    if (flags & F_LEFT) emit_n(s, ' ', pad);
}

static void format_integer(sink *s, unsigned long long v, int negative, int base, int upper,
                           int width, int precision, int flags) {
    char buf[72];
    int n = 0;
    const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (precision != 0 || v) do { buf[sizeof(buf) - 1 - n++] = set[v % base]; v /= base; } while (v);
    while (n < precision && n < 64) buf[sizeof(buf) - 1 - n++] = '0';
    char prefix[4] = {0};
    int p = 0;
    if (negative) prefix[p++] = '-';
    else if (flags & F_PLUS) prefix[p++] = '+';
    else if (flags & F_SPACE) prefix[p++] = ' ';
    if ((flags & F_ALT) && base == 16 && n && buf[sizeof(buf) - n] != '0') { prefix[p++] = '0'; prefix[p++] = upper ? 'X' : 'x'; }
    if ((flags & F_ALT) && base == 8 && (n == 0 || buf[sizeof(buf) - n] != '0')) buf[sizeof(buf) - 1 - n++] = '0';
    if (precision >= 0) flags &= ~F_ZERO;
    emit_number(s, buf + sizeof(buf) - n, (size_t)n, prefix, width, flags);
}

/* Decimal digits of a non-negative finite double: fixed notation. */
static int fixed_digits(double v, int precision, char *out, size_t cap) {
    if (precision > 40) precision = 40;
    /* Round at the requested precision. */
    double rounding = 0.5;
    for (int i = 0; i < precision; ++i) rounding /= 10.0;
    v += rounding;
    int n = 0;
    double ip = v >= 1.8446744073709552e19 ? 0 : (double)(unsigned long long)v;
    if (v >= 1.8446744073709552e19) {
        /* Huge: emit via scaling. */
        int exp10 = 0;
        double t = v;
        while (t >= 10.0) { t /= 10.0; ++exp10; }
        for (int i = 0; i <= exp10 && (size_t)n < cap - 1; ++i) {
            int d = (int)t; out[n++] = (char)('0' + d); t = (t - d) * 10.0;
        }
        ip = v;
    } else {
        char tmp[24];
        int m = 0;
        unsigned long long iv = (unsigned long long)v;
        do { tmp[m++] = (char)('0' + iv % 10); iv /= 10; } while (iv);
        while (m && (size_t)n < cap - 1) out[n++] = tmp[--m];
    }
    if (precision > 0 && (size_t)n < cap - 2) {
        out[n++] = '.';
        double frac = v >= 1.8446744073709552e19 ? 0 : v - ip;
        for (int i = 0; i < precision && (size_t)n < cap - 1; ++i) {
            frac *= 10.0;
            int d = (int)frac;
            if (d > 9) d = 9;
            out[n++] = (char)('0' + d);
            frac -= d;
        }
    }
    return n;
}

static void format_float(sink *s, double v, char conv, int width, int precision, int flags) {
    char prefix[2] = {0};
    if (__builtin_signbit(v)) { prefix[0] = '-'; v = -v; }
    else if (flags & F_PLUS) prefix[0] = '+';
    else if (flags & F_SPACE) prefix[0] = ' ';
    int upper = conv == 'F' || conv == 'E' || conv == 'G';
    if (__builtin_isnan(v) || __builtin_isinf(v)) {
        const char *text = __builtin_isnan(v) ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        emit_number(s, text, 3, prefix, width, flags & ~F_ZERO);
        return;
    }
    if (precision < 0) precision = 6;
    char buf[400];
    int n = 0;
    char lower = (char)(conv | 32);
    int exponent = 0;
    if (v != 0.0) {
        double t = v;
        while (t >= 10.0) { t /= 10.0; ++exponent; }
        while (t < 1.0) { t *= 10.0; --exponent; }
    }
    if (lower == 'g') {
        int p = precision ? precision : 1;
        if (exponent < -4 || exponent >= p) { lower = 'e'; precision = p - 1; }
        else { lower = 'f'; precision = p - 1 - exponent; }
        if (!(flags & F_ALT)) {
            /* Strip trailing zeros after formatting. */
            char tmp[400];
            int m;
            if (lower == 'f') m = fixed_digits(v, precision, tmp, sizeof(tmp));
            else {
                double mant = v; int e = exponent;
                if (v != 0.0) { for (int i = 0; i < (e < 0 ? -e : e); ++i) mant = e < 0 ? mant * 10 : mant / 10; }
                m = fixed_digits(mant, precision, tmp, sizeof(tmp));
                if (tmp[0] == '1' && tmp[1] == '0' && mant >= 9.5) { e++; m = fixed_digits(mant / 10, precision, tmp, sizeof(tmp)); }
                if (strchr(tmp, '.')) { while (m && tmp[m - 1] == '0') --m; if (m && tmp[m - 1] == '.') --m; }
                tmp[m++] = upper ? 'E' : 'e';
                tmp[m++] = e < 0 ? '-' : '+';
                int ae = e < 0 ? -e : e;
                if (ae >= 100) tmp[m++] = (char)('0' + ae / 100);
                tmp[m++] = (char)('0' + (ae / 10) % 10);
                tmp[m++] = (char)('0' + ae % 10);
                emit_number(s, tmp, (size_t)m, prefix, width, flags);
                return;
            }
            if (memchr(tmp, '.', (size_t)m)) { while (m && tmp[m - 1] == '0') --m; if (m && tmp[m - 1] == '.') --m; }
            emit_number(s, tmp, (size_t)m, prefix, width, flags);
            return;
        }
    }
    if (lower == 'f') {
        n = fixed_digits(v, precision, buf, sizeof(buf));
        if ((flags & F_ALT) && !precision) buf[n++] = '.';
    } else {
        double mant = v;
        int e = exponent;
        if (v != 0.0) for (int i = 0; i < (e < 0 ? -e : e); ++i) mant = e < 0 ? mant * 10 : mant / 10;
        n = fixed_digits(mant, precision, buf, sizeof(buf));
        if (buf[0] == '1' && buf[1] == '0') { /* rounding carried: 9.99 -> 10.0 */
            e++;
            n = fixed_digits(mant / 10, precision, buf, sizeof(buf));
        }
        buf[n++] = upper ? 'E' : 'e';
        buf[n++] = e < 0 ? '-' : '+';
        int ae = e < 0 ? -e : e;
        if (ae >= 100) buf[n++] = (char)('0' + ae / 100);
        buf[n++] = (char)('0' + (ae / 10) % 10);
        buf[n++] = (char)('0' + ae % 10);
    }
    emit_number(s, buf, (size_t)n, prefix, width, flags);
}

static int format(sink *s, const char *fmt, va_list ap) {
    for (; *fmt; ++fmt) {
        if (*fmt != '%') { emit(s, *fmt); continue; }
        ++fmt;
        int flags = 0;
        for (;; ++fmt) {
            if (*fmt == '-') flags |= F_LEFT;
            else if (*fmt == '+') flags |= F_PLUS;
            else if (*fmt == ' ') flags |= F_SPACE;
            else if (*fmt == '#') flags |= F_ALT;
            else if (*fmt == '0') flags |= F_ZERO;
            else break;
        }
        int width = 0;
        if (*fmt == '*') { width = va_arg(ap, int); if (width < 0) { flags |= F_LEFT; width = -width; } ++fmt; }
        else while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
        int precision = -1;
        if (*fmt == '.') {
            ++fmt;
            precision = 0;
            if (*fmt == '*') { precision = va_arg(ap, int); ++fmt; }
            else while (isdigit((unsigned char)*fmt)) precision = precision * 10 + (*fmt++ - '0');
        }
        int length = 0; /* 1 hh 2 h 3 l 4 ll 5 z/j/t 6 L */
        if (*fmt == 'h') { length = 2; if (*++fmt == 'h') { length = 1; ++fmt; } }
        else if (*fmt == 'l') { length = 3; if (*++fmt == 'l') { length = 4; ++fmt; } }
        else if (*fmt == 'z' || *fmt == 'j' || *fmt == 't') { length = 5; ++fmt; }
        else if (*fmt == 'L') { length = 6; ++fmt; }
        char conv = *fmt;
        switch (conv) {
        case 'd': case 'i': {
            long long v = length >= 3 ? va_arg(ap, long long) : va_arg(ap, int);
            if (length == 1) v = (signed char)v; else if (length == 2) v = (short)v;
            format_integer(s, v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v, v < 0, 10, 0, width, precision, flags);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v = length >= 3 ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned);
            if (length == 1) v = (unsigned char)v; else if (length == 2) v = (unsigned short)v;
            format_integer(s, v, 0, conv == 'o' ? 8 : conv == 'u' ? 10 : 16, conv == 'X', width, precision,
                           flags & ~(F_PLUS | F_SPACE));
            break;
        }
        case 'p': {
            void *p = va_arg(ap, void *);
            format_integer(s, (unsigned long long)(uintptr_t)p, 0, 16, 0, width, precision, flags | F_ALT);
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);
            if (!(flags & F_LEFT)) emit_n(s, ' ', width - 1);
            emit(s, c);
            if (flags & F_LEFT) emit_n(s, ' ', width - 1);
            break;
        }
        case 's': {
            const char *str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            size_t n = precision >= 0 ? strnlen(str, (size_t)precision) : strlen(str);
            if (!(flags & F_LEFT)) emit_n(s, ' ', width - (int)n);
            emit_s(s, str, n);
            if (flags & F_LEFT) emit_n(s, ' ', width - (int)n);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v = length == 6 ? (double)va_arg(ap, long double) : va_arg(ap, double);
            format_float(s, v, conv == 'a' ? 'e' : conv == 'A' ? 'E' : conv, width, precision, flags);
            break;
        }
        case 'n': {
            int *out = va_arg(ap, int *);
            *out = (int)s->length;
            break;
        }
        case '%': emit(s, '%'); break;
        case 0: --fmt; break;
        default: emit(s, '%'); emit(s, conv); break;
        }
    }
    return (int)s->length;
}

int vsnprintf(char *buffer, size_t size, const char *fmt, va_list ap) {
    sink s = { buffer, size, 0, 0 };
    int n = format(&s, fmt, ap);
    if (size) buffer[s.length < size ? s.length : size - 1] = 0;
    return n;
}
int vsprintf(char *buffer, const char *fmt, va_list ap) { return vsnprintf(buffer, (size_t)INT_MAX, fmt, ap); }
int vfprintf(FILE *f, const char *fmt, va_list ap) {
    sink s = { 0, 0, 0, f };
    int n = format(&s, fmt, ap);
    return f->error ? -1 : n;
}
int vprintf(const char *fmt, va_list ap) { return vfprintf(stdout, fmt, ap); }
int printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfprintf(stdout, fmt, ap); va_end(ap); return n; }
int fprintf(FILE *f, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfprintf(f, fmt, ap); va_end(ap); return n; }
int sprintf(char *b, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vsprintf(b, fmt, ap); va_end(ap); return n; }
int snprintf(char *b, size_t size, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vsnprintf(b, size, fmt, ap); va_end(ap); return n; }
char *emuru_vformat(const char *fmt, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(0, 0, fmt, copy);
    va_end(copy);
    char *out = malloc((size_t)n + 1);
    if (out) vsnprintf(out, (size_t)n + 1, fmt, ap);
    return out;
}
char *emuru_format(const char *fmt, ...) { va_list ap; va_start(ap, fmt); char *r = emuru_vformat(fmt, ap); va_end(ap); return r; }

/* ---- formatted input -----------------------------------------------------*/
typedef struct { const char *text; FILE *stream; int count; int pending; } source;

static int src_get(source *s) {
    s->count++;
    if (s->stream) return fgetc(s->stream);
    if (!*s->text) { s->count--; return EOF; }
    return (unsigned char)*s->text++;
}
static void src_unget(source *s, int c) {
    if (c == EOF) return;
    s->count--;
    if (s->stream) ungetc(c, s->stream); else s->text--;
}

static int scan(source *src, const char *fmt, va_list ap) {
    int assigned = 0;
    for (; *fmt; ++fmt) {
        if (isspace((unsigned char)*fmt)) {
            int c;
            while ((c = src_get(src)) != EOF && isspace(c)) {}
            src_unget(src, c);
            continue;
        }
        if (*fmt != '%' || fmt[1] == '%') {
            if (*fmt == '%') ++fmt;
            int c = src_get(src);
            if (c != (unsigned char)*fmt) { src_unget(src, c); return assigned ? assigned : (c == EOF ? EOF : 0); }
            continue;
        }
        ++fmt;
        int suppress = 0;
        if (*fmt == '*') { suppress = 1; ++fmt; }
        int width = 0;
        while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
        int length = 0;
        if (*fmt == 'h') { length = 2; if (*++fmt == 'h') { length = 1; ++fmt; } }
        else if (*fmt == 'l') { length = 3; if (*++fmt == 'l') { length = 4; ++fmt; } }
        else if (*fmt == 'z' || *fmt == 'j' || *fmt == 't') { length = 4; ++fmt; }
        else if (*fmt == 'L') { length = 5; ++fmt; }
        char conv = *fmt;
        if (conv != 'c' && conv != '[' && conv != 'n') {
            int c;
            while ((c = src_get(src)) != EOF && isspace(c)) {}
            if (c == EOF) return assigned ? assigned : EOF;
            src_unget(src, c);
        }
        if (!width) width = INT_MAX;
        char buf[512];
        int n = 0;
        if (conv == 'n') { if (!suppress) *va_arg(ap, int *) = src->count; continue; }
        if (conv == 'c') {
            if (width == INT_MAX) width = 1;
            char *out = suppress ? 0 : va_arg(ap, char *);
            for (int i = 0; i < width; ++i) {
                int c = src_get(src);
                if (c == EOF) return assigned ? assigned : EOF;
                if (out) out[i] = (char)c;
            }
            if (!suppress) assigned++;
            continue;
        }
        if (conv == 's' || conv == '[') {
            char set[256] = {0};
            int invert = 0;
            if (conv == '[') {
                ++fmt;
                if (*fmt == '^') { invert = 1; ++fmt; }
                if (*fmt == ']') { set[']'] = 1; ++fmt; }
                for (; *fmt && *fmt != ']'; ++fmt) {
                    if (fmt[1] == '-' && fmt[2] && fmt[2] != ']') {
                        for (int c = (unsigned char)fmt[0]; c <= (unsigned char)fmt[2]; ++c) set[c] = 1;
                        fmt += 2;
                    } else set[(unsigned char)*fmt] = 1;
                }
            }
            char *out = suppress ? 0 : va_arg(ap, char *);
            int c;
            while (n < width && (c = src_get(src)) != EOF) {
                int accept = conv == 's' ? !isspace(c) : (set[c] ^ invert);
                if (!accept) { src_unget(src, c); break; }
                if (out) out[n] = (char)c;
                n++;
            }
            if (!n) return assigned;
            if (out) { out[n] = 0; assigned++; }
            continue;
        }
        /* numeric: gather candidate characters */
        int c;
        int is_float = conv == 'f' || conv == 'e' || conv == 'g' || conv == 'E' || conv == 'G' || conv == 'a';
        while (n < width && n < (int)sizeof(buf) - 1 && (c = src_get(src)) != EOF) {
            int ok = isxdigit(c) || c == '-' || c == '+' || ((c | 32) == 'x' && !is_float) ||
                     (is_float && (c == '.' || (c | 32) == 'e' || (c | 32) == 'n' || (c | 32) == 'i' || (c | 32) == 'f' || (c | 32) == 'a'));
            if ((c == '-' || c == '+') && n && (buf[n - 1] | 32) != 'e') ok = 0;
            if (!ok) { src_unget(src, c); break; }
            buf[n++] = (char)c;
        }
        buf[n] = 0;
        char *end;
        if (is_float) {
            double v = strtod(buf, &end);
            if (end == buf) return assigned;
            for (char *p = buf + n; p > end; --p) src_unget(src, (unsigned char)p[-1]);
            if (!suppress) {
                if (length == 3) *va_arg(ap, double *) = v;
                else if (length == 5) *va_arg(ap, long double *) = v;
                else *va_arg(ap, float *) = (float)v;
                assigned++;
            }
        } else {
            int base = conv == 'd' || conv == 'u' ? 10 : conv == 'o' ? 8 : conv == 'i' ? 0 : 16;
            unsigned long long v = strtoull(buf, &end, base);
            if (conv == 'd' || conv == 'i') v = (unsigned long long)strtoll(buf, &end, base);
            if (end == buf) return assigned;
            for (char *p = buf + n; p > end; --p) src_unget(src, (unsigned char)p[-1]);
            if (!suppress) {
                if (conv == 'p') *va_arg(ap, void **) = (void *)(uintptr_t)v;
                else if (length == 1) *va_arg(ap, char *) = (char)v;
                else if (length == 2) *va_arg(ap, short *) = (short)v;
                else if (length >= 3) *va_arg(ap, long long *) = (long long)v;
                else *va_arg(ap, int *) = (int)v;
                assigned++;
            }
        }
    }
    return assigned;
}

int vsscanf(const char *input, const char *fmt, va_list ap) { source s = { input, 0, 0, 0 }; return scan(&s, fmt, ap); }
int vfscanf(FILE *f, const char *fmt, va_list ap) { source s = { 0, f, 0, 0 }; return scan(&s, fmt, ap); }
int vscanf(const char *fmt, va_list ap) { return vfscanf(stdin, fmt, ap); }
int sscanf(const char *input, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vsscanf(input, fmt, ap); va_end(ap); return n; }
int fscanf(FILE *f, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfscanf(f, fmt, ap); va_end(ap); return n; }
int scanf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfscanf(stdin, fmt, ap); va_end(ap); return n; }
