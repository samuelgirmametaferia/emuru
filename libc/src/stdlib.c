#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <emuru/bootstrap.h>
#include <emuru/object.h>

int errno;

/* ---- exit ---------------------------------------------------------------*/
static void (*exit_handlers[32])(void);
static int exit_count;
int atexit(void (*function)(void)) {
    if (exit_count >= 32) return -1;
    exit_handlers[exit_count++] = function;
    return 0;
}
void __libc_fini(void);
__attribute__((noreturn)) void exit(int status) {
    while (exit_count) exit_handlers[--exit_count]();
    __libc_fini();
    emuru_exit(status);
}
__attribute__((noreturn)) void _Exit(int status) { emuru_exit(status); }
__attribute__((noreturn)) void abort(void) { __libc_fini(); emuru_exit(134); }
void __assert_fail(const char *expression, const char *file, int line, const char *function) {
    fprintf(stderr, "assertion failed: %s (%s:%d in %s)\n", expression, file, line, function);
    abort();
}

/* ---- integer conversion -------------------------------------------------*/
static unsigned long long parse_unsigned(const char *s, char **end, int base, int *negative, int *overflow) {
    const char *start = s;
    while (isspace((unsigned char)*s)) ++s;
    *negative = 0;
    if (*s == '-') { *negative = 1; ++s; } else if (*s == '+') ++s;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x' && isxdigit((unsigned char)s[2])) {
        s += 2; base = 16;
    } else if (base == 0 && s[0] == '0') base = 8;
    else if (base == 0) base = 10;
    unsigned long long value = 0;
    int any = 0;
    *overflow = 0;
    for (;; ++s) {
        int digit;
        if (isdigit((unsigned char)*s)) digit = *s - '0';
        else if (isalpha((unsigned char)*s)) digit = (*s | 32) - 'a' + 10;
        else break;
        if (digit >= base) break;
        any = 1;
        if (value > (ULLONG_MAX - (unsigned)digit) / (unsigned)base) *overflow = 1;
        else value = value * base + digit;
    }
    if (end) *end = (char *)(any ? s : start);
    return value;
}
long long strtoll(const char *s, char **end, int base) {
    int negative, overflow;
    unsigned long long v = parse_unsigned(s, end, base, &negative, &overflow);
    if (overflow || (!negative && v > (unsigned long long)LLONG_MAX) ||
        (negative && v > (unsigned long long)LLONG_MAX + 1)) {
        errno = ERANGE;
        return negative ? LLONG_MIN : LLONG_MAX;
    }
    return negative ? -(long long)v : (long long)v;
}
unsigned long long strtoull(const char *s, char **end, int base) {
    int negative, overflow;
    unsigned long long v = parse_unsigned(s, end, base, &negative, &overflow);
    if (overflow) { errno = ERANGE; return ULLONG_MAX; }
    return negative ? -v : v;
}
long strtol(const char *s, char **end, int base) { return (long)strtoll(s, end, base); }
unsigned long strtoul(const char *s, char **end, int base) { return (unsigned long)strtoull(s, end, base); }
intmax_t strtoimax(const char *s, char **end, int base) { return strtoll(s, end, base); }
uintmax_t strtoumax(const char *s, char **end, int base) { return strtoull(s, end, base); }
int atoi(const char *s) { return (int)strtol(s, 0, 10); }
long atol(const char *s) { return strtol(s, 0, 10); }
long long atoll(const char *s) { return strtoll(s, 0, 10); }

/* ---- floating conversion ------------------------------------------------*/
double strtod(const char *s, char **end) {
    const char *start = s;
    while (isspace((unsigned char)*s)) ++s;
    int negative = 0;
    if (*s == '-') { negative = 1; ++s; } else if (*s == '+') ++s;
    if (!emuru_strncasecmp(s, "inf", 3)) {
        s += 3; if (!emuru_strncasecmp(s, "inity", 5)) s += 5;
        if (end) *end = (char *)s;
        return negative ? -__builtin_inf() : __builtin_inf();
    }
    if (!emuru_strncasecmp(s, "nan", 3)) { if (end) *end = (char *)(s + 3); return __builtin_nan(""); }
    unsigned long long mantissa = 0;
    int digits = 0, exponent = 0, any = 0;
    for (; isdigit((unsigned char)*s); ++s) {
        any = 1;
        if (digits < 19) { mantissa = mantissa * 10 + (*s - '0'); if (mantissa) ++digits; }
        else ++exponent;
    }
    if (*s == '.') {
        ++s;
        for (; isdigit((unsigned char)*s); ++s) {
            any = 1;
            if (digits < 19) { mantissa = mantissa * 10 + (*s - '0'); if (mantissa) ++digits; --exponent; }
        }
    }
    if (!any) { if (end) *end = (char *)start; return 0; }
    if ((*s | 32) == 'e') {
        const char *e = s + 1;
        int eneg = 0, ev = 0, eany = 0;
        if (*e == '-') { eneg = 1; ++e; } else if (*e == '+') ++e;
        for (; isdigit((unsigned char)*e); ++e) { eany = 1; if (ev < 10000) ev = ev * 10 + (*e - '0'); }
        if (eany) { s = e; exponent += eneg ? -ev : ev; }
    }
    if (end) *end = (char *)s;
    double value = (double)mantissa;
    /* Scale with exact powers of ten in two steps to limit rounding error. */
    static const double powers[] = {1e1, 1e2, 1e4, 1e8, 1e16, 1e32, 1e64, 1e128, 1e256};
    int e = exponent < 0 ? -exponent : exponent;
    double scale = 1.0;
    for (int bit = 0; bit < 9 && e; ++bit, e >>= 1) if (e & 1) scale *= powers[bit];
    if (e) scale = __builtin_inf();
    value = exponent < 0 ? value / scale : value * scale;
    if (value == __builtin_inf()) errno = ERANGE;
    return negative ? -value : value;
}
float strtof(const char *s, char **end) { return (float)strtod(s, end); }
long double strtold(const char *s, char **end) { return strtod(s, end); }
double atof(const char *s) { return strtod(s, 0); }

/* ---- arithmetic ---------------------------------------------------------*/
int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }
long long llabs(long long v) { return v < 0 ? -v : v; }
div_t div(int a, int b) { div_t r = {a / b, a % b}; return r; }
ldiv_t ldiv(long a, long b) { ldiv_t r = {a / b, a % b}; return r; }
lldiv_t lldiv(long long a, long long b) { lldiv_t r = {a / b, a % b}; return r; }

/* ---- random -------------------------------------------------------------*/
static unsigned long long rng_state = 0x853c49e6748fea9bULL;
static unsigned next_random(unsigned long long *state) {
    *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
    unsigned long long x = *state;
    return (unsigned)((x ^ (x >> 22)) >> (22 + (x >> 61)));
}
int rand(void) { return (int)(next_random(&rng_state) & RAND_MAX); }
void srand(unsigned seed) { rng_state = seed * 2654435761ULL + 1; }

/* ---- sorting ------------------------------------------------------------*/
static void swap_bytes(char *a, char *b, size_t n) {
    while (n--) { char t = *a; *a++ = *b; *b++ = t; }
}
static void insertion_sort(char *base, size_t count, size_t size, int (*cmp)(const void *, const void *)) {
    for (size_t i = 1; i < count; ++i)
        for (size_t j = i; j > 0 && cmp(base + (j - 1) * size, base + j * size) > 0; --j)
            swap_bytes(base + (j - 1) * size, base + j * size, size);
}
void qsort(void *array, size_t count, size_t size, int (*cmp)(const void *, const void *)) {
    char *base = array;
    while (count > 12) {
        char *mid = base + (count / 2) * size, *last = base + (count - 1) * size;
        if (cmp(base, mid) > 0) swap_bytes(base, mid, size);
        if (cmp(mid, last) > 0) swap_bytes(mid, last, size);
        if (cmp(base, mid) > 0) swap_bytes(base, mid, size);
        swap_bytes(mid, base, size); /* pivot to front */
        size_t i = 1, j = count - 1;
        for (;;) {
            while (i <= j && cmp(base + i * size, base) < 0) ++i;
            while (j >= i && cmp(base + j * size, base) > 0) --j;
            if (i >= j) break;
            swap_bytes(base + i * size, base + j * size, size);
            ++i; --j;
        }
        swap_bytes(base, base + j * size, size);
        /* Recurse into the smaller side, loop on the larger. */
        size_t left = j, right = count - j - 1;
        if (left < right) { qsort(base, left, size, cmp); base += (j + 1) * size; count = right; }
        else { qsort(base + (j + 1) * size, right, size, cmp); count = left; }
    }
    insertion_sort(base, count, size, cmp);
}
void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*cmp)(const void *, const void *)) {
    const char *b = base;
    while (count) {
        const char *mid = b + (count / 2) * size;
        int c = cmp(key, mid);
        if (!c) return (void *)mid;
        if (c > 0) { b = mid + size; count -= count / 2 + 1; } else count /= 2;
    }
    return 0;
}

/* ---- environment --------------------------------------------------------*/
#define ENV_MAX 64
static char *environment_table[ENV_MAX + 1];
static int environment_count;
static int set_variable(const char *name, const char *value, int overwrite);
static void env_defaults(void) {
    static int ready;
    if (ready) return;
    ready = 1;
    set_variable("HOME", "/home/system", 1);
    set_variable("PATH", "/system/bin", 1);
    set_variable("USER", "system", 1);
    set_variable("SHELL", "/system/bin/sh", 1);
    set_variable("TERM", "xterm-256color", 1);
    set_variable("PWD", "/home/system", 1);
}
static int env_find(const char *name, size_t len) {
    for (int i = 0; i < environment_count; ++i)
        if (!strncmp(environment_table[i], name, len) && environment_table[i][len] == '=') return i;
    return -1;
}
char *getenv(const char *name) {
    env_defaults();
    int i = env_find(name, strlen(name));
    return i < 0 ? 0 : environment_table[i] + strlen(name) + 1;
}
static int set_variable(const char *name, const char *value, int overwrite) {
    size_t len = strlen(name);
    if (!len || strchr(name, '=')) { errno = EINVAL; return -1; }
    int i = env_find(name, len);
    if (i >= 0 && !overwrite) return 0;
    char *entry = malloc(len + strlen(value) + 2);
    if (!entry) return -1;
    memcpy(entry, name, len);
    entry[len] = '=';
    strcpy(entry + len + 1, value);
    if (i >= 0) { environment_table[i] = entry; return 0; }
    if (environment_count >= ENV_MAX) { free(entry); errno = ENOMEM; return -1; }
    environment_table[environment_count++] = entry;
    environment_table[environment_count] = 0;
    return 0;
}
int emuru_unsetenv(const char *name) {
    int i = env_find(name, strlen(name));
    if (i < 0) return 0;
    environment_table[i] = environment_table[--environment_count];
    environment_table[environment_count] = 0;
    return 0;
}
int emuru_setenv(const char *name, const char *value) { return set_variable(name, value, 1); }
void __env_init(void) { env_defaults(); }
char **emuru_environ(void) { env_defaults(); return environment_table; }

int system(const char *command) {
    if (!command) return emuru_env()->launcher != 0;
    char path[96];
    const char *space = strchr(command, ' ');
    size_t n = space ? (size_t)(space - command) : strlen(command);
    if (command[0] == '/') { if (n >= sizeof(path)) return -1; memcpy(path, command, n); path[n] = 0; }
    else snprintf(path, sizeof(path), "/system/bin/%.*s", (int)n, command);
    emuru_process child;
    emuru_pipe none = { 0 };
    if (emuru_process_spawn(path, space ? space + 1 : "", EMURU_GRANT_FILES_READ, none, &child) < 0) return -1;
    long status = emuru_process_wait(child.pid);
    char buffer[4096];
    long got;
    while ((got = emuru_pipe_read(child.output, buffer, sizeof(buffer))) > 0)
        fwrite(buffer, 1, (size_t)got, stdout);
    emuru_object_close(child.output.token);
    emuru_process_reap(child.pid);
    return (int)status;
}

int mblen(const char *s, size_t n) {
    if (!s || !n) return 0;
    unsigned char c = (unsigned char)*s;
    if (!c) return 0;
    int len = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    return (size_t)len <= n ? len : -1;
}
