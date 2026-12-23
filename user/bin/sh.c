/* sh - the Emuru shell.
 *
 * One shell for every terminal: the GUI terminal emulator, the text-mode
 * console and scripts all run this program and nothing else. It speaks to its
 * host through two pipes carrying plain terminal bytes (VT100/ANSI), exactly
 * like a POSIX shell behind a pty, and every command it runs is a separate
 * process built from /system/bin.
 *
 * Authority is explicit. A child receives only the capabilities its role
 * needs: file tools get the filesystem, GUI programs in /system/apps also get
 * the GPU and input, and only shells and a few wrappers get the launcher.
 * Job control uses the process-control capability the kernel issued at spawn;
 * there is no ambient "kill any pid" power.
 *
 * Language: pipelines, && || ; &, redirection (< > >> and 2>&1), quoting,
 * $VAR ${VAR} $? $# $@ $(cmd) $((expr)), globbing, aliases, if/elif/else,
 * for, while/until, break/continue, and builtins (cd export unset set exit
 * history alias type test read kill jobs fg wait source ...).
 */
#include "cu.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <emuru/bootstrap.h>
#include <emuru/ark.h>

#define LINE_MAX_BYTES 1024
#define MAX_STAGES 12
#define MAX_JOBS 16
#define HISTORY_MAX 256

/* ---- global state ----------------------------------------------------------- */
static int last_status;
static int exit_requested, exit_code;
static int loop_signal;               /* 1 break, 2 continue */
static int loop_depth;
static int interactive;               /* line editor on: host is a terminal */
static int host_is_tty;               /* our own stdout reaches a terminal */
static int script_depth;
static char *positional[16];
static int positional_count;
static char script_name[CU_PATH] = "sh";

typedef struct { char *name, *value; } alias_t;
static alias_t aliases[64];
static int alias_count;

static char *history[HISTORY_MAX];
static int history_count;

/* ---- output sink: terminal stdout or a capture buffer ----------------------- */
typedef struct { char *buf; size_t n, cap; int capture; } sink_t;
static sink_t terminal_sink;
static sink_t *out_sink = &terminal_sink;

static void sink_put(sink_t *s, const char *data, size_t n) {
    if (!s->capture) {
        fwrite(data, 1, n, stdout);
        fflush(stdout);
        return;
    }
    if (s->n + n + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 256;
        while (cap < s->n + n + 1) cap *= 2;
        char *grown = realloc(s->buf, cap);
        if (!grown) return;
        s->buf = grown;
        s->cap = cap;
    }
    memcpy(s->buf + s->n, data, n);
    s->n += n;
    s->buf[s->n] = 0;
}

static void outf(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void outf(const char *format, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
    if (n > 0) sink_put(out_sink, line, (size_t)n);
}

static void errf(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void errf(const char *format, ...) {
    char line[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    cu_error("sh", "%s", line);
}

/* ---- raw terminal input ------------------------------------------------------ */
static int stdin_open = 1;
/* One byte from the host: 1 got a byte, 0 nothing yet, -1 end of input. */
/* Idle polling backs off: 1.5 ms while bytes are flowing, doubling to one
 * frame (16 ms) when nothing happens, so an idle shell wakes ~60 times a
 * second instead of ~600. Any activity snaps it back. */
static uint64_t idle_backoff_us = 1500;
static void idle_reset(void) { idle_backoff_us = 1500; }
static void idle_sleep(void) {
    emuru_sleep_us(idle_backoff_us);
    if (idle_backoff_us < 16000) idle_backoff_us = idle_backoff_us * 2 > 16000 ? 16000 : idle_backoff_us * 2;
}

/* Keys typed ahead while a quick command ran, handed back to the editor. */
static unsigned char typeahead[256];
static int typeahead_len, typeahead_pos;

static int input_poll(unsigned char *byte) {
    if (typeahead_pos < typeahead_len) {
        *byte = typeahead[typeahead_pos++];
        if (typeahead_pos == typeahead_len) typeahead_pos = typeahead_len = 0;
        return 1;
    }
    const emuru_environment *env = emuru_env();
    if (!env->stdin_pipe || !stdin_open) return -1;
    long r = emuru_pipe_read((emuru_pipe){ env->stdin_pipe }, byte, 1);
    if (r == 1) return 1;
    if (r == EMURU_EAGAIN) return 0;
    stdin_open = 0;
    return -1;
}

/* At the prompt the only thing to wait for is a key (or a background job,
 * checked between waits): sleep in the kernel until the input pipe has data,
 * up to 250 ms, instead of polling. */
static void prompt_wait(void) {
    const emuru_environment *env = emuru_env();
    if (typeahead_len > typeahead_pos) return;
    if (env->stdin_pipe && emuru_pipe_wait((emuru_pipe){ env->stdin_pipe }, 250000) >= 0) return;
    idle_sleep();
}

/* Escape sequences arriving while a program runs in the foreground are the
 * terminal talking to the shell (keys, size reports), not program input:
 * returns 1 when `b` belongs to one. A size report (CSI 8;rows;cols t)
 * updates LINES and COLUMNS for the next commands. */
static int tty_escape(unsigned char b) {
    static int state;
    static char params[16];
    static int length;
    if (state == 0) {
        if (b != 0x1b) return 0;
        state = 1;
        return 1;
    }
    if (state == 1) {
        if (b == '[' || b == 'O') { state = 2; length = 0; return 1; }
        state = 0;
        return 1;
    }
    if ((b >= '0' && b <= '9') || b == ';' || b == '?') {
        if (length < (int)sizeof(params) - 1) params[length++] = (char)b;
        return 1;
    }
    params[length] = 0;
    state = 0;
    if (b == 't' && !strncmp(params, "8;", 2)) {
        int r = atoi(params + 2);
        const char *semi = strchr(params + 2, ';');
        int c = semi ? atoi(semi + 1) : 0;
        char text[16];
        if (c > 10) { snprintf(text, sizeof(text), "%d", c); emuru_setenv("COLUMNS", text); }
        if (r > 4) { snprintf(text, sizeof(text), "%d", r); emuru_setenv("LINES", text); }
    }
    return 1;
}

/* ---- process / job bookkeeping ---------------------------------------------- */
typedef struct {
    emuru_process proc;
    int alive, status;
    char name[32];
} stage_t;

typedef struct {
    int id, used, count, done_reported;
    stage_t stages[MAX_STAGES];
    char text[96];
    uint64_t last_pid;
} job_t;
static job_t jobs[MAX_JOBS];

/* Process-list snapshot, refreshed at most every 4 ms. A snapshot taken
 * before a spawn does not contain the child, so every spawn invalidates it:
 * otherwise a fast child looked dead at once and its output was dropped. */
static uint64_t process_list_at;
static void process_list_stale(void) { process_list_at = 0; }

static int process_alive(uint64_t pid) {
    static emuru_process_info list[128];
    static long count;
    uint64_t now = emuru_time_us();
    uint64_t checked_at = process_list_at;
    if (now - checked_at > 4000 || checked_at == 0) {
        process_list_at = now;
        count = emuru_system_processes(list, 128);
    }
    for (long i = 0; i < count; ++i)
        if (list[i].pid == pid) return 1;
    return 0;
}

static void stage_finish(stage_t *s) {
    if (!s->alive) return;
    long r = emuru_process_wait(s->proc.pid);
    emuru_process_reap(s->proc.pid);
    s->status = r < 0 ? 126 : (int)(r & 0xff);
    if (r == 137) s->status = 137;
    s->alive = 0;
    if (s->proc.control) { emuru_object_close(s->proc.control); s->proc.control = 0; }
}

/* ---- tokenizer --------------------------------------------------------------- */
enum { T_WORD, T_SEMI, T_AMP, T_ANDAND, T_OROR, T_PIPE, T_LT, T_GT, T_GTGT, T_NL };
typedef struct { int kind, fd; char *text; } tok;

typedef struct { tok *v; int n, cap; int incomplete; } toklist;

static void tok_push(toklist *l, int kind, int fd, char *text) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = realloc(l->v, sizeof(tok) * (size_t)l->cap);
    }
    l->v[l->n++] = (tok){ kind, fd, text };
}

static void tok_free(toklist *l) {
    for (int i = 0; i < l->n; ++i) free(l->v[i].text);
    free(l->v);
    l->v = 0;
    l->n = l->cap = 0;
}

/* Scans one word starting at *p, keeping quotes in the raw text. */
static char *scan_word(const char **p, int *incomplete) {
    const char *s = *p;
    size_t cap = 32, n = 0;
    char *out = malloc(cap);
    while (*s) {
        char c = *s;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ';' || c == '&' || c == '|' ||
            c == '<' || c == '>')
            break;
        const char *start = s;
        size_t len = 1;
        if (c == '\\') {
            len = s[1] ? 2 : 1;
        } else if (c == '\'') {
            const char *q = strchr(s + 1, '\'');
            if (!q) { *incomplete = 1; q = s + strlen(s) - 1; }
            len = (size_t)(q - s) + 1;
        } else if (c == '"') {
            const char *q = s + 1;
            while (*q && *q != '"') { if (*q == '\\' && q[1]) ++q; ++q; }
            if (!*q) { *incomplete = 1; q = s + strlen(s) - 1; }
            len = (size_t)(q - s) + 1;
        } else if (c == '$' && (s[1] == '(' || s[1] == '{')) {
            char open = s[1], close = open == '(' ? ')' : '}';
            int depth = 0;
            const char *q = s + 1;
            for (; *q; ++q) {
                if (*q == open) ++depth;
                else if (*q == close && --depth == 0) break;
                else if (*q == '\'') { const char *e = strchr(q + 1, '\''); if (e) q = e; }
            }
            if (!*q) { *incomplete = 1; q = s + strlen(s) - 1; }
            len = (size_t)(q - s) + 1;
        }
        if (n + len + 1 > cap) { while (n + len + 1 > cap) cap *= 2; out = realloc(out, cap); }
        memcpy(out + n, start, len);
        n += len;
        s += len;
    }
    out[n] = 0;
    *p = s;
    return out;
}

static void tokenize(const char *src, toklist *l) {
    memset(l, 0, sizeof(*l));
    const char *p = src;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r') { ++p; continue; }
        if (*p == '#') { while (*p && *p != '\n') ++p; continue; }
        if (*p == '\\' && p[1] == '\n') { p += 2; continue; }
        if (*p == '\n') { tok_push(l, T_NL, 0, 0); ++p; continue; }
        if (*p == ';') { tok_push(l, T_SEMI, 0, 0); ++p; continue; }
        if (*p == '&') {
            if (p[1] == '&') { tok_push(l, T_ANDAND, 0, 0); p += 2; }
            else { tok_push(l, T_AMP, 0, 0); ++p; }
            continue;
        }
        if (*p == '|') {
            if (p[1] == '|') { tok_push(l, T_OROR, 0, 0); p += 2; }
            else { tok_push(l, T_PIPE, 0, 0); ++p; }
            continue;
        }
        if (*p == '<') { tok_push(l, T_LT, 0, 0); ++p; continue; }
        if (*p == '>') {
            if (p[1] == '>') { tok_push(l, T_GTGT, 1, 0); p += 2; }
            else { tok_push(l, T_GT, 1, 0); ++p; }
            continue;
        }
        /* "2>" style file-descriptor prefix */
        if (isdigit((unsigned char)*p) && (p[1] == '>' || p[1] == '<')) {
            int fd = *p - '0';
            p++;
            if (*p == '>' && p[1] == '>') { tok_push(l, T_GTGT, fd, 0); p += 2; }
            else if (*p == '>') { tok_push(l, T_GT, fd, 0); ++p; }
            else { tok_push(l, T_LT, fd, 0); ++p; }
            continue;
        }
        tok_push(l, T_WORD, 0, scan_word(&p, &l->incomplete));
    }
}

/* ---- keyword helpers ----------------------------------------------------------- */
static int is_kw(const tok *t, const char *kw) { return t->kind == T_WORD && !strcmp(t->text, kw); }

static int cmd_pos(const tok *t, int i, int from) {
    if (i == from) return 1;
    int k = t[i - 1].kind;
    if (k == T_SEMI || k == T_AMP || k == T_ANDAND || k == T_OROR || k == T_PIPE || k == T_NL) return 1;
    if (k == T_WORD) {
        static const char *lead[] = { "then", "do", "else", "elif", "if", "while", "until", "!", 0 };
        for (int j = 0; lead[j]; ++j) if (!strcmp(t[i - 1].text, lead[j])) return 1;
    }
    return 0;
}

/* Finds `kw` at nesting depth 0 between from..to; -1 if absent. `stop2`
 * and `stop3` are alternates reported with the same depth rule. */
static int find_kw(const tok *t, int from, int to, const char *kw, const char *alt1, const char *alt2, int base) {
    int depth = 0;
    for (int i = from; i < to; ++i) {
        if (t[i].kind != T_WORD || !cmd_pos(t, i, base)) continue;
        const char *w = t[i].text;
        if (!strcmp(w, "if") || !strcmp(w, "for") || !strcmp(w, "while") || !strcmp(w, "until")) { ++depth; continue; }
        if (!strcmp(w, "fi") || !strcmp(w, "done")) {
            if (depth == 0 && !strcmp(w, kw)) return i;
            if (depth > 0) --depth;
            continue;
        }
        if (depth == 0 && (!strcmp(w, kw) || (alt1 && !strcmp(w, alt1)) || (alt2 && !strcmp(w, alt2)))) return i;
    }
    return -1;
}

static int is_compound_start(const tok *t, int i) {
    return t[i].kind == T_WORD && (!strcmp(t[i].text, "if") || !strcmp(t[i].text, "for") ||
                                   !strcmp(t[i].text, "while") || !strcmp(t[i].text, "until"));
}

/* Index one past the end of the item starting at i (before its separator). */
static int item_end(const tok *t, int i, int to) {
    if (i < to && is_compound_start(t, i)) {
        int end = find_kw(t, i + 1, to, !strcmp(t[i].text, "if") ? "fi" : "done", 0, 0, i);
        return end < 0 ? to : end + 1;
    }
    int j = i;
    while (j < to) {
        int k = t[j].kind;
        if (k == T_SEMI || k == T_NL || k == T_AMP || k == T_ANDAND || k == T_OROR) break;
        ++j;
    }
    return j;
}

/* ---- variables --------------------------------------------------------------- */
static const char *var_get(const char *name) {
    if (!strcmp(name, "?")) { static char buf[16]; snprintf(buf, sizeof(buf), "%d", last_status); return buf; }
    if (!strcmp(name, "#")) { static char buf[16]; snprintf(buf, sizeof(buf), "%d", positional_count > 0 ? positional_count - 1 : 0); return buf; }
    if (!strcmp(name, "$")) { static char buf[24]; snprintf(buf, sizeof(buf), "%llu", (unsigned long long)emuru_env()->pid); return buf; }
    if (!strcmp(name, "0")) return script_name;
    if (name[0] >= '1' && name[0] <= '9' && !name[1]) {
        int i = name[0] - '0';
        return i < positional_count ? positional[i] : "";
    }
    const char *v = getenv(name);
    return v ? v : "";
}

static int is_name_char(int c) { return isalnum(c) || c == '_'; }

/* ---- expansion --------------------------------------------------------------- */
typedef struct { char *s; unsigned char *lit; size_t n, cap; int started, glob; } fbuild;
typedef struct { char **v; int n, cap; } flist;

static void fb_put(fbuild *f, char c, int literal) {
    if (f->n + 2 > f->cap) {
        f->cap = f->cap ? f->cap * 2 : 64;
        f->s = realloc(f->s, f->cap);
        f->lit = realloc(f->lit, f->cap);
    }
    f->s[f->n] = c;
    f->lit[f->n++] = (unsigned char)literal;
    f->s[f->n] = 0;
    f->started = 1;
    if (!literal && (c == '*' || c == '?' || c == '[')) f->glob = 1;
}

static void fl_add(flist *l, char *s) {
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 16; l->v = realloc(l->v, sizeof(char *) * (size_t)l->cap); }
    l->v[l->n++] = s;
}

static void fl_free(flist *l) {
    for (int i = 0; i < l->n; ++i) free(l->v[i]);
    free(l->v);
    l->v = 0;
    l->n = l->cap = 0;
}

static int string_order(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Expands a glob pattern (already escaped for literal parts) into `out`. */
static void glob_walk(const char *shown_base, const char *real_base, const char *rest, flist *out, int *budget) {
    if (!*rest) { fl_add(out, strdup(shown_base)); --*budget; return; }
    char comp[128];
    size_t n = strcspn(rest, "/");
    if (n >= sizeof(comp)) return;
    memcpy(comp, rest, n);
    comp[n] = 0;
    const char *next = rest[n] == '/' ? rest + n + 1 : rest + n;
    int last = rest[n] == 0;
    char shown[CU_PATH], real[CU_PATH];
    if (!strpbrk(comp, "*?[\\")) {
        /* plain component: no directory scan */
        if (shown_base[0] && strcmp(shown_base, "/")) snprintf(shown, sizeof(shown), "%s/%s", shown_base, comp);
        else if (!strcmp(shown_base, "/")) snprintf(shown, sizeof(shown), "/%s", comp);
        else snprintf(shown, sizeof(shown), "%s", comp);
        cu_resolve(shown, real, sizeof(real));
        int kind = cu_stat(real, 0);
        if (kind && (last || kind == 1)) glob_walk(shown, real, next, out, budget);
        return;
    }
    cu_entry *list;
    int count = cu_list(real_base, &list);
    if (count < 0) return;
    for (int i = 0; i < count && *budget > 0; ++i) {
        if (list[i].name[0] == '.' && comp[0] != '.') continue;
        if (!cu_glob_match(comp, list[i].name)) continue;
        if (!last && !list[i].dir) continue;
        if (shown_base[0] && strcmp(shown_base, "/")) snprintf(shown, sizeof(shown), "%s/%s", shown_base, list[i].name);
        else if (!strcmp(shown_base, "/")) snprintf(shown, sizeof(shown), "/%s", list[i].name);
        else snprintf(shown, sizeof(shown), "%s", list[i].name);
        cu_join(real, sizeof(real), real_base, list[i].name);
        glob_walk(shown, real, next, out, budget);
    }
    free(list);
}

static void field_finish(flist *out, fbuild *f) {
    if (!f->started) return;
    if (!f->s) {
        /* An empty quoted word ('' or "") is a real, empty field. */
        fl_add(out, strdup(""));
        f->started = f->glob = 0;
        return;
    }
    if (f->glob) {
        /* Escape literal glob metacharacters so the matcher treats them plainly. */
        char *pat = malloc(f->n * 2 + 2);
        size_t m = 0;
        for (size_t i = 0; i < f->n; ++i) {
            if (f->lit[i] && strchr("*?[\\", f->s[i])) pat[m++] = '\\';
            pat[m++] = f->s[i];
        }
        pat[m] = 0;
        flist found = { 0 };
        int budget = 512;
        if (pat[0] == '/') glob_walk("/", "/", pat + 1, &found, &budget);
        else glob_walk("", cu_cwd(), pat, &found, &budget);
        if (found.n) {
            qsort(found.v, (size_t)found.n, sizeof(char *), string_order);
            for (int i = 0; i < found.n; ++i) fl_add(out, found.v[i]);
            free(found.v);
        } else {
            fl_add(out, strdup(f->s));
        }
        free(pat);
    } else {
        fl_add(out, strdup(f->s));
    }
    f->n = 0;
    f->s[0] = 0;
    f->started = f->glob = 0;
}

static int run_text(const char *text);
static char *run_capture(const char *text);

/* Evaluates + - * / % and parentheses over integers. */
static const char *arith_p;
static long arith_expr(void);
static void arith_space(void) { while (*arith_p == ' ' || *arith_p == '\t') ++arith_p; }
static long arith_atom(void) {
    arith_space();
    if (*arith_p == '(') { ++arith_p; long v = arith_expr(); arith_space(); if (*arith_p == ')') ++arith_p; return v; }
    if (*arith_p == '-') { ++arith_p; return -arith_atom(); }
    if (*arith_p == '+') { ++arith_p; return arith_atom(); }
    if (isdigit((unsigned char)*arith_p)) { char *e; long v = strtol(arith_p, &e, 0); arith_p = e; return v; }
    if (*arith_p == '$') ++arith_p;
    if (is_name_char((unsigned char)*arith_p)) {
        char name[48];
        size_t n = 0;
        while (is_name_char((unsigned char)*arith_p) && n < sizeof(name) - 1) name[n++] = *arith_p++;
        name[n] = 0;
        return atol(var_get(name));
    }
    return 0;
}
static long arith_term(void) {
    long v = arith_atom();
    for (;;) {
        arith_space();
        if (*arith_p == '*') { ++arith_p; v *= arith_atom(); }
        else if (*arith_p == '/') { ++arith_p; long d = arith_atom(); v = d ? v / d : 0; }
        else if (*arith_p == '%') { ++arith_p; long d = arith_atom(); v = d ? v % d : 0; }
        else return v;
    }
}
static long arith_expr(void) {
    long v = arith_term();
    for (;;) {
        arith_space();
        if (*arith_p == '+') { ++arith_p; v += arith_term(); }
        else if (*arith_p == '-') { ++arith_p; v -= arith_term(); }
        else return v;
    }
}

/* Appends expansion text to the current field; unquoted text is split. */
static void emit_value(flist *out, fbuild *f, const char *value, int quoted) {
    for (const char *p = value; *p; ++p) {
        if (!quoted && (*p == ' ' || *p == '\t' || *p == '\n')) { field_finish(out, f); continue; }
        fb_put(f, *p, quoted);
    }
}

static void expand_word(const char *w, flist *out) {
    fbuild f = { 0 };
    const char *p = w;
    if (*p == '~' && (p[1] == 0 || p[1] == '/')) {
        const char *home = getenv("HOME");
        for (const char *h = home ? home : "/home/system"; *h; ++h) fb_put(&f, *h, 1);
        ++p;
    }
    while (*p) {
        char c = *p;
        if (c == '\\') {
            if (p[1]) { fb_put(&f, p[1], 1); p += 2; } else ++p;
        } else if (c == '\'') {
            f.started = 1;
            for (++p; *p && *p != '\''; ++p) fb_put(&f, *p, 1);
            if (*p) ++p;
        } else if (c == '"' || c == '$') {
            int quoted = c == '"';
            if (quoted) { f.started = 1; ++p; }
            while (*p && (!quoted || *p != '"')) {
                if (*p == '\\' && quoted) {
                    if (strchr("\"\\$`", p[1]) && p[1]) { fb_put(&f, p[1], 1); p += 2; }
                    else { fb_put(&f, '\\', 1); ++p; }
                    continue;
                }
                if (*p != '$') {
                    if (!quoted) break;
                    fb_put(&f, *p++, 1);
                    continue;
                }
                /* $ expansions */
                if (p[1] == '(' && p[2] == '(') {
                    const char *start = p + 3;
                    int depth = 0;
                    const char *q = start;
                    for (; *q; ++q) {
                        if (*q == '(') ++depth;
                        else if (*q == ')') { if (depth == 0) break; --depth; }
                    }
                    char expr[256];
                    size_t len = (size_t)(q - start);
                    if (len >= sizeof(expr)) len = sizeof(expr) - 1;
                    memcpy(expr, start, len);
                    expr[len] = 0;
                    char num[32];
                    arith_p = expr;
                    snprintf(num, sizeof(num), "%ld", arith_expr());
                    emit_value(out, &f, num, quoted);
                    p = *q ? q + 1 : q;
                    if (*p == ')') ++p;
                } else if (p[1] == '(') {
                    int depth = 0;
                    const char *start = p + 2, *q = p + 1;
                    for (; *q; ++q) {
                        if (*q == '(') ++depth;
                        else if (*q == ')' && --depth == 0) break;
                    }
                    char *cmd = strndup(start, (size_t)(q - start));
                    char *result = run_capture(cmd);
                    free(cmd);
                    if (result) { emit_value(out, &f, result, quoted); free(result); }
                    p = *q ? q + 1 : q;
                } else if (p[1] == '{') {
                    const char *q = strchr(p + 2, '}');
                    if (!q) { fb_put(&f, '$', 1); ++p; continue; }
                    char name[64], def[128] = "";
                    size_t n = (size_t)(q - (p + 2));
                    char spec[200];
                    if (n >= sizeof(spec)) n = sizeof(spec) - 1;
                    memcpy(spec, p + 2, n);
                    spec[n] = 0;
                    size_t k = 0;
                    while (spec[k] && is_name_char((unsigned char)spec[k]) && k < sizeof(name) - 1) { name[k] = spec[k]; ++k; }
                    if (!k && (spec[0] == '?' || spec[0] == '#')) { name[0] = spec[0]; k = 1; }
                    name[k] = 0;
                    const char *value = var_get(name);
                    if (spec[k] == ':' && (spec[k + 1] == '-' || spec[k + 1] == '=')) {
                        emuru_strlcpy(def, spec + k + 2, sizeof(def));
                        if (!*value) value = def;
                    } else if (spec[k] == '-') {
                        emuru_strlcpy(def, spec + k + 1, sizeof(def));
                        if (!getenv(name)) value = def;
                    }
                    if (spec[0] == '#' && k == 0) {
                        char num[24];
                        snprintf(num, sizeof(num), "%zu", strlen(var_get(spec + 1)));
                        emit_value(out, &f, num, quoted);
                    } else {
                        emit_value(out, &f, value, quoted);
                    }
                    p = q + 1;
                } else if (p[1] == '@' || p[1] == '*') {
                    for (int i = 1; i < positional_count; ++i) {
                        if (i > 1) { if (quoted && p[1] == '@') { /* separate args */ } fb_put(&f, ' ', quoted); }
                        for (const char *s = positional[i]; *s; ++s) fb_put(&f, *s, quoted);
                    }
                    p += 2;
                } else if (is_name_char((unsigned char)p[1]) && !isdigit((unsigned char)p[1])) {
                    char name[64];
                    size_t n = 0;
                    const char *q = p + 1;
                    while (is_name_char((unsigned char)*q) && n < sizeof(name) - 1) name[n++] = *q++;
                    name[n] = 0;
                    emit_value(out, &f, var_get(name), quoted);
                    p = q;
                } else if (isdigit((unsigned char)p[1]) || p[1] == '?' || p[1] == '#' || p[1] == '$') {
                    char name[2] = { p[1], 0 };
                    emit_value(out, &f, var_get(name), quoted);
                    p += 2;
                } else {
                    fb_put(&f, '$', 1);
                    ++p;
                }
            }
            if (quoted && *p == '"') ++p;
            if (!quoted && *p == '$') continue;
        } else {
            fb_put(&f, c, 0);
            ++p;
        }
    }
    field_finish(out, &f);
    free(f.s);
    free(f.lit);
}

/* Like expand_word but always one field (no splitting/globbing), for
 * redirection targets and assignments. */
static char *expand_single(const char *w) {
    flist l = { 0 };
    expand_word(w, &l);
    size_t total = 1;
    for (int i = 0; i < l.n; ++i) total += strlen(l.v[i]) + 1;
    char *s = malloc(total);
    s[0] = 0;
    for (int i = 0; i < l.n; ++i) {
        if (i) strcat(s, " ");
        strcat(s, l.v[i]);
    }
    fl_free(&l);
    return s;
}

/* ---- command lookup --------------------------------------------------------- */
static int find_in_path(const char *name, char *out, size_t size) {
    if (strchr(name, '/')) {
        if (cu_resolve(name, out, size)) return 0;
        return cu_stat(out, 0) == 2;
    }
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/system/bin:/system/apps";
    char dir[CU_PATH];
    while (*path) {
        size_t n = strcspn(path, ":");
        if (n && n < sizeof(dir)) {
            memcpy(dir, path, n);
            dir[n] = 0;
            char candidate[CU_PATH];
            cu_join(candidate, sizeof(candidate), dir, name);
            if (cu_stat(candidate, 0) == 2) { emuru_strlcpy(out, candidate, size); return 1; }
        }
        path += n;
        if (*path == ':') ++path;
    }
    return 0;
}

/* The grant policy: least authority by role. */
static unsigned grants_for(const char *abs, const char *name) {
    const emuru_environment *env = emuru_env();
    /* LEASE hands on this shell's elevation, if live: `ark elevate` then
     * `rm ~/Locked/x` works for the lease's lifetime, in this terminal only. */
    /* A program the user built (tcc, a download) is named by whatever its
     * author chose, so names earn nothing outside /system: it gets files and,
     * if this shell has them, a window's GPU and input. No ark, lease,
     * launcher or network unless a system tool hands them on. */
    if (strncmp(abs, "/system/", 8)) {
        unsigned u = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE;
        if (env->gpu) u |= EMURU_GRANT_GPU;
        if (env->input) u |= EMURU_GRANT_INPUT;
        if (env->topics) u |= EMURU_GRANT_TOPICS;
        return u;
    }
    unsigned g = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LEASE;
    static const char *spawners[] = { "sh", "xargs", "env", "time", "watch", "timeout", "nohup", "nice", "bench", "agent", 0 };
    for (int i = 0; spawners[i]; ++i)
        if (!strcmp(name, spawners[i])) { g |= EMURU_GRANT_LAUNCHER; if (env->ark) g |= EMURU_GRANT_ARK; }
    static const char *brokered[] = { "ark", "ps", "top", "audit", "capabilities", "trace", "whoami", "id",
                                      "users", "power", "shutdown", "reboot", "lock", "unlock", "fsck", "defrag",
                                      "df", "agent", 0 };
    for (int i = 0; brokered[i]; ++i)
        if (!strcmp(name, brokered[i]) && env->ark) g |= EMURU_GRANT_ARK;
    if (!strcmp(name, "trace") && env->ark) g |= EMURU_GRANT_TRACE;
    /* The network goes to the tools that use it, and to nested shells and
     * scripts (which may run them); libc drops it if we were not given it. */
    static const char *networked[] = { "get", "net", "sh", "agent", "mcpd", 0 };
    for (int i = 0; networked[i]; ++i)
        if (!strcmp(name, networked[i]) && env->network) g |= EMURU_GRANT_NETWORK;
    /* Robot programs find each other through topics. A shell passes the right
     * on to programs the user built as well: opening one is still checked. */
    static const char *robotic[] = { "topic", "armd", "agent", "mcpd", "sh", "bench", 0 };
    for (int i = 0; robotic[i]; ++i)
        if (!strcmp(name, robotic[i]) && env->topics) g |= EMURU_GRANT_TOPICS;
    /* app opens GUI apps (it hands on GPU and input); gpu queries Rayleigh. */
    if (!strcmp(name, "app") || !strcmp(name, "gpu") || !strcmp(name, "fps") || !strcmp(name, "media") ||
        !strcmp(name, "screenshot") ||
        !strncmp(abs, "/system/apps/", 13)) {
        if (env->gpu) g |= EMURU_GRANT_GPU;
        if (env->input) g |= EMURU_GRANT_INPUT;
        g |= EMURU_GRANT_LAUNCHER;
        if (env->ark) g |= EMURU_GRANT_ARK;
        if (env->topics) g |= EMURU_GRANT_TOPICS;
        /* The launcher passes trace only to apps whose manifest declares it
         * (Scope); libc drops it if this shell was not given it. */
        if (env->ark && !strcmp(name, "app")) g |= EMURU_GRANT_TRACE;
    }
    return g;
}

/* ---- commands ----------------------------------------------------------------- */
typedef struct {
    char **argv;
    int argc;
    char *in_file, *out_file;
    int append, dup_err;
    char *assign_name[8], *assign_value[8];
    int assigns;
} cmd_t;

static void cmd_free(cmd_t *c) {
    for (int i = 0; i < c->argc; ++i) free(c->argv[i]);
    free(c->argv);
    free(c->in_file);
    free(c->out_file);
    for (int i = 0; i < c->assigns; ++i) { free(c->assign_name[i]); free(c->assign_value[i]); }
}

static int is_assignment(const char *w) {
    if (!(isalpha((unsigned char)*w) || *w == '_')) return 0;
    const char *p = w;
    while (is_name_char((unsigned char)*p)) ++p;
    return *p == '=';
}

static int is_builtin(const char *name);
static int is_builtin_cmd(cmd_t *c);
static int run_builtin(cmd_t *c);

static void alias_expand(char **first, flist *words) {
    for (int depth = 0; depth < 4; ++depth) {
        const char *value = 0;
        for (int i = 0; i < alias_count; ++i)
            if (!strcmp(aliases[i].name, *first)) { value = aliases[i].value; break; }
        if (!value) return;
        toklist l;
        tokenize(value, &l);
        flist head = { 0 };
        for (int i = 0; i < l.n; ++i) if (l.v[i].kind == T_WORD) expand_word(l.v[i].text, &head);
        tok_free(&l);
        if (!head.n) return;
        free(*first);
        /* splice: head words, then the remaining words */
        flist merged = { 0 };
        for (int i = 0; i < head.n; ++i) fl_add(&merged, head.v[i]);
        for (int i = 1; i < words->n; ++i) fl_add(&merged, words->v[i]);
        free(head.v);
        free(words->v);
        *words = merged;
        *first = words->v[0];
    }
}

/* Builds a cmd_t from tokens [from,to). Returns 0, or -1 on a syntax error. */
static int build_cmd(const tok *t, int from, int to, cmd_t *c) {
    memset(c, 0, sizeof(*c));
    flist words = { 0 };
    int seen_word = 0;
    for (int i = from; i < to; ++i) {
        if (t[i].kind == T_WORD) {
            if (!seen_word && is_assignment(t[i].text) && c->assigns < 8) {
                const char *eq = strchr(t[i].text, '=');
                c->assign_name[c->assigns] = strndup(t[i].text, (size_t)(eq - t[i].text));
                c->assign_value[c->assigns] = expand_single(eq + 1);
                c->assigns++;
                continue;
            }
            seen_word = 1;
            expand_word(t[i].text, &words);
        } else if (t[i].kind == T_LT || t[i].kind == T_GT || t[i].kind == T_GTGT) {
            int kind = t[i].kind, fd = t[i].fd;
            if (i + 1 >= to) { errf("syntax error: missing file after redirection"); fl_free(&words); return -1; }
            const char *target = t[i + 1].text;
            if (t[i + 1].kind != T_WORD) { errf("syntax error near redirection"); fl_free(&words); return -1; }
            ++i;
            if (kind != T_LT && fd == 1 && target[0] == '&') continue;
            if (kind != T_LT && fd == 2) {
                if (target[0] == '&') { c->dup_err = 1; continue; }
                /* stderr and stdout share one stream here; 2>file is redirected
                 * together with stdout only when stdout is untouched. */
                free(c->out_file);
                c->out_file = expand_single(target);
                c->append = kind == T_GTGT;
                continue;
            }
            char *file = expand_single(target);
            if (kind == T_LT) { free(c->in_file); c->in_file = file; }
            else { free(c->out_file); c->out_file = file; c->append = kind == T_GTGT; }
        } else {
            errf("syntax error near unexpected token");
            fl_free(&words);
            return -1;
        }
    }
    if (words.n) {
        char *first = words.v[0];
        alias_expand(&first, &words);
    }
    c->argv = words.v;
    c->argc = words.n;
    return 0;
}

/* ---- running a pipeline ------------------------------------------------------ */
typedef struct {
    emuru_pipe wr;          /* write end into the stage, 0 when closed */
    char *data;
    size_t len, off;
    int tty;                /* forwards the shell's own input */
    char line[256];
    int line_len;
} feed_t;

static void feed_close(feed_t *f) {
    if (f->wr.token) { emuru_object_close(f->wr.token); f->wr.token = 0; }
    free(f->data);
    f->data = 0;
}

/* Spawns the processes of one pipeline and waits (or backgrounds it). */
static int run_pipeline(cmd_t *cmds, int n, int background, const char *text) {
    const emuru_environment *env = emuru_env();
    /* A window program typed alone at the prompt opens its window and hands
     * the prompt back, as a launcher would (it is an ordinary job: `jobs`,
     * `kill %N` and `fg` apply). */
    if (!background && interactive && n == 1 && cmds[0].argc && !is_builtin_cmd(&cmds[0]) &&
        !cmds[0].in_file && !cmds[0].out_file) {
        char app[CU_PATH];
        if (find_in_path(cmds[0].argv[0], app, sizeof(app)) && !strncmp(app, "/system/apps/", 13)) background = 1;
    }
    job_t *job = 0;
    for (int i = 0; i < MAX_JOBS; ++i) if (!jobs[i].used) { job = &jobs[i]; break; }
    if (!job) { errf("too many jobs"); return 1; }
    memset(job, 0, sizeof(*job));
    static int next_id = 1;
    job->id = next_id++;
    job->used = 1;
    emuru_strlcpy(job->text, text, sizeof(job->text));

    feed_t feeds[MAX_STAGES];
    memset(feeds, 0, sizeof(feeds));
    emuru_pipe carry = { 0 };         /* output of the previous stage */
    char *builtin_output = 0;
    size_t builtin_length = 0;
    int ok = 1;
    int status = 0;
    char *capture_for_last = 0;
    (void)capture_for_last;

    for (int i = 0; i < n && ok; ++i) {
        cmd_t *c = &cmds[i];
        int last = i == n - 1;
        if (!c->argc) continue;
        if (is_builtin_cmd(c)) {
            sink_t capture = { 0 };
            capture.capture = 1;
            sink_t *saved = out_sink;
            out_sink = last && !c->out_file && !background ? saved : &capture;
            status = run_builtin(c);
            out_sink = saved;
            if (carry.token) { emuru_object_close(carry.token); carry.token = 0; }
            free(builtin_output);
            builtin_output = 0;
            builtin_length = 0;
            if (capture.capture && out_sink != &capture && capture.buf) {
                if (last && c->out_file) {
                    char abs[CU_PATH];
                    if (!cu_resolve(c->out_file, abs, sizeof(abs)))
                        cu_write_file(abs, capture.buf, capture.n, c->append);
                    free(capture.buf);
                } else {
                    builtin_output = capture.buf;
                    builtin_length = capture.n;
                }
            }
            continue;
        }
        char abs[CU_PATH];
        const char *base = cu_basename(c->argv[0]);
        if (!find_in_path(c->argv[0], abs, sizeof(abs))) {
            errf("%s: command not found", c->argv[0]);
            status = 127;
            ok = 0;
            break;
        }
        /* argument string: argv[1..] joined, quoted when they contain spaces */
        char args[1400];
        args[0] = 0;
        for (int a = 1; a < c->argc; ++a) {
            const char *w = c->argv[a];
            int plain = *w && !strpbrk(w, " \t\"'\\$&|;<>()*?#");
            if (a > 1) emuru_strlcat(args, " ", sizeof(args));
            if (plain) emuru_strlcat(args, w, sizeof(args));
            else {
                emuru_strlcat(args, "'", sizeof(args));
                for (const char *s = w; *s; ++s) {
                    if (*s == '\'') emuru_strlcat(args, "'\\''", sizeof(args));
                    else { char ch[2] = { *s, 0 }; emuru_strlcat(args, ch, sizeof(args)); }
                }
                emuru_strlcat(args, "'", sizeof(args));
            }
        }
        /* temporary assignments become part of the child's environment */
        char *saved_env[8];
        for (int a = 0; a < c->assigns; ++a) {
            const char *old = getenv(c->assign_name[a]);
            saved_env[a] = old ? strdup(old) : 0;
            emuru_setenv(c->assign_name[a], c->assign_value[a]);
        }
        /* Argument 0 is the command name the user typed. */
        emuru_pipe input = carry;
        carry.token = 0;
        feed_t *feed = &feeds[i];
        if (i == 0 || c->in_file || builtin_output) {
            emuru_pipe rd, wr;
            if (emuru_pipe_create(&rd, &wr) < 0) { errf("cannot create pipe"); ok = 0; break; }
            input = rd;
            feed->wr = wr;
            if (c->in_file) {
                char file[CU_PATH];
                size_t length = 0;
                if (cu_resolve(c->in_file, file, sizeof(file)) || !(feed->data = cu_read_file(file, &length))) {
                    errf("%s: cannot open for reading", c->in_file);
                    status = 1;
                    ok = 0;
                    break;
                }
                feed->len = length;
            } else if (builtin_output) {
                feed->data = builtin_output;
                feed->len = builtin_length;
                builtin_output = 0;
            } else if (env->stdin_pipe && !background) {
                feed->tty = 1;
            } else {
                feed->len = 0;
            }
        }
        unsigned grants = grants_for(abs, base);
        stage_t *stage = &job->stages[job->count];
        memset(stage, 0, sizeof(*stage));
        /* isatty(): only the stage whose output reaches the terminal sees
         * EMURU_TTY=1 (colours, columns); pipes, files and $() get plain text. */
        int to_terminal = host_is_tty && last && !c->out_file && !background && !out_sink->capture;
        emuru_setenv("EMURU_TTY", to_terminal ? "1" : "0");
        long r = emuru_process_spawn(abs, args, grants, input, &stage->proc);
        emuru_setenv("EMURU_TTY", host_is_tty ? "1" : "0");
        for (int a = 0; a < c->assigns; ++a) {
            if (saved_env[a]) { emuru_setenv(c->assign_name[a], saved_env[a]); free(saved_env[a]); }
            else emuru_unsetenv(c->assign_name[a]);
        }
        if (r < 0) {
            errf("%s: cannot start (%ld)", c->argv[0], r);
            status = 126;
            ok = 0;
            if (input.token) emuru_object_close(input.token);
            break;
        }
        /* The child received its own reader; ours would leak one capability
         * slot per command (a long script ran out of all 64). */
        if (input.token) emuru_object_close(input.token);
        process_list_stale();
        stage->alive = 1;
        emuru_strlcpy(stage->name, base, sizeof(stage->name));
        job->last_pid = stage->proc.pid;
        job->count++;
        carry = stage->proc.output;
    }
    free(builtin_output);

    int last_output_owner = carry.token != 0;
    /* ---- wait loop ---- */
    emuru_pipe out_pipe = carry;
    char *out_path = 0;
    uint64_t out_offset = 0;
    emuru_file out_file = { 0 };
    int out_to_file = 0;
    if (ok && job->count && last_output_owner && !background) {
        cmd_t *c = &cmds[n - 1];
        if (c->out_file) {
            char abs[CU_PATH];
            if (!strcmp(c->out_file, "/dev/null")) {
                out_to_file = 2;
            } else if (cu_resolve(c->out_file, abs, sizeof(abs))) {
                errf("%s: path too long", c->out_file);
            } else {
                unsigned flags = EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | (c->append ? 0 : EMURU_OPEN_TRUNCATE);
                if (emuru_namespace_open(emuru_root_namespace(), abs, flags, &out_file) < 0) {
                    errf("%s: cannot open for writing", c->out_file);
                } else {
                    out_to_file = 1;
                    uint64_t size = 0;
                    if (c->append && cu_stat(abs, &size) == 2) out_offset = size;
                }
            }
        }
    }
    (void)out_path;

    /* Output bound for a file is gathered into large writes. */
    static char *file_buf;
    size_t file_len = 0;
    enum { FILE_BUF = 64 * 1024 };
    if (out_to_file == 1 && !file_buf) file_buf = malloc(FILE_BUF);
#define FILE_PUT(data, n) do { \
        size_t n_ = (size_t)(n); \
        if (!file_buf) { emuru_file_write(out_file, out_offset, (data), n_); out_offset += n_; break; } \
        if (file_len + n_ > FILE_BUF) { emuru_file_write(out_file, out_offset, file_buf, file_len); out_offset += file_len; file_len = 0; } \
        if (n_ > FILE_BUF) { emuru_file_write(out_file, out_offset, (data), n_); out_offset += n_; break; } \
        memcpy(file_buf + file_len, (data), n_); file_len += n_; \
    } while (0)

    int interrupted = 0;
    /* Keys typed in a command's first moments are usually the next command,
     * typed ahead: hold them unechoed, and if the command finishes quickly
     * give them back to the prompt instead of losing them. */
    uint64_t hold_until = emuru_time_us() + 300000;
    int holding = 1;
    if (ok && job->count && !background) {
        char buf[2048];
        for (;;) {
            int activity = 0;
            /* feed input */
            for (int i = 0; i < n; ++i) {
                feed_t *f = &feeds[i];
                if (!f->wr.token) continue;
                if (f->tty && holding && emuru_time_us() >= hold_until) {
                    holding = 0;
                    if (f->line_len) sink_put(out_sink, f->line, (size_t)f->line_len);
                }
                if (f->tty) {
                    unsigned char b;
                    int got;
                    while ((got = input_poll(&b)) > 0) {
                        activity = 1;
                        if (tty_escape(b)) continue;
                        if (b == 3) {
                            interrupted = 1;
                            for (int s = 0; s < job->count; ++s)
                                if (job->stages[s].alive) emuru_process_terminate(&job->stages[s].proc);
                            sink_put(out_sink, "^C\r\n", 4);
                        } else if (b == 4) {
                            if (f->line_len) { emuru_pipe_write(f->wr, f->line, (size_t)f->line_len); f->line_len = 0; }
                            feed_close(f);
                            break;
                        } else if (b == '\r' || b == '\n') {
                            if (holding) { holding = 0; sink_put(out_sink, f->line, (size_t)f->line_len); }
                            f->line[f->line_len++] = '\n';
                            sink_put(out_sink, "\r\n", 2);
                            emuru_pipe_write(f->wr, f->line, (size_t)f->line_len);
                            f->line_len = 0;
                        } else if (b == 0x7f || b == 8) {
                            if (f->line_len) { f->line_len--; if (!holding) sink_put(out_sink, "\b \b", 3); }
                        } else if (b >= 32 && f->line_len < (int)sizeof(f->line) - 2) {
                            f->line[f->line_len++] = (char)b;
                            if (!holding) sink_put(out_sink, (char *)&b, 1);
                        }
                    }
                    if (got < 0 && f->wr.token) { feed_close(f); }
                } else if (f->off < f->len) {
                    long w = emuru_pipe_write(f->wr, f->data + f->off, f->len - f->off > 1024 ? 1024 : f->len - f->off);
                    if (w > 0) { f->off += (size_t)w; activity = 1; }
                    else if (w == EMURU_EPIPE) f->off = f->len;
                    if (f->off >= f->len) feed_close(f);
                } else {
                    feed_close(f);
                }
            }
            /* No stage reads the terminal (input redirected, or closed with
             * ^D): the shell still watches it for ^C and size reports. */
            int tty_feed = 0;
            for (int i = 0; i < n; ++i) if (feeds[i].tty && feeds[i].wr.token) tty_feed = 1;
            if (!tty_feed && interactive) {
                unsigned char b;
                while (input_poll(&b) > 0) {
                    activity = 1;
                    if (tty_escape(b) || b != 3) continue;
                    interrupted = 1;
                    for (int s = 0; s < job->count; ++s)
                        if (job->stages[s].alive) emuru_process_terminate(&job->stages[s].proc);
                    sink_put(out_sink, "^C\r\n", 4);
                }
            }
            /* drain output */
            if (out_pipe.token) {
                long r = emuru_pipe_read(out_pipe, buf, sizeof(buf));
                if (r > 0) {
                    activity = 1;
                    if (out_to_file == 1) {
                        FILE_PUT(buf, r);
                    } else if (out_to_file == 0) {
                        sink_put(out_sink, buf, (size_t)r);
                    }
                } else if (r == EMURU_EPIPE) {
                    emuru_object_close(out_pipe.token);
                    out_pipe.token = 0;
                }
            }
            /* liveness */
            int alive = 0;
            for (int s = 0; s < job->count; ++s) {
                stage_t *st = &job->stages[s];
                if (st->alive && !process_alive(st->proc.pid)) {
                    if (s == job->count - 1 && out_pipe.token) {
                        /* last stage gone: drain what remains */
                        long r;
                        while ((r = emuru_pipe_read(out_pipe, buf, sizeof(buf))) > 0) {
                            if (out_to_file == 1) FILE_PUT(buf, r);
                            else if (out_to_file == 0) sink_put(out_sink, buf, (size_t)r);
                        }
                        emuru_object_close(out_pipe.token);
                        out_pipe.token = 0;
                    }
                    stage_finish(st);
                }
                if (st->alive) alive = 1;
            }
            if (!alive && !out_pipe.token) break;
            if (!alive) { emuru_object_close(out_pipe.token); out_pipe.token = 0; break; }
            /* Nothing moved: sleep in the kernel until the job writes (or
             * exits, closing its pipe) or a key arrives; at most 16 ms, so
             * jobs writing to files are still noticed promptly. */
            if (activity) idle_reset();
            else if (out_pipe.token) emuru_pipe_wait(out_pipe, 16000);
            else idle_sleep();
        }
        if (out_to_file == 1) {
            if (file_len) emuru_file_write(out_file, out_offset, file_buf, file_len);
            emuru_object_close(out_file.token);
        }
#undef FILE_PUT
        /* An unfinished line typed while the command ran goes to the prompt. */
        for (int i = 0; i < n; ++i)
            if (feeds[i].tty && feeds[i].line_len && !interrupted) {
                int room = (int)sizeof(typeahead) - typeahead_len;
                int k = feeds[i].line_len < room ? feeds[i].line_len : room;
                memcpy(typeahead + typeahead_len, feeds[i].line, (size_t)k);
                typeahead_len += k;
                feeds[i].line_len = 0;
            }
        for (int i = 0; i < n; ++i) feed_close(&feeds[i]);
        status = interrupted ? 130 : job->stages[job->count - 1].status;
        for (int s = 0; s < job->count; ++s) stage_finish(&job->stages[s]);
        job->used = 0;
        if (out_pipe.token) emuru_object_close(out_pipe.token);
    } else if (ok && job->count && background) {
        outf("[%d] %llu\n", job->id, (unsigned long long)job->last_pid);
        job->stages[job->count - 1].proc.output = out_pipe;   /* drained by service_jobs */
        for (int i = 0; i < n; ++i) feed_close(&feeds[i]);
        status = 0;
    } else {
        for (int i = 0; i < n; ++i) feed_close(&feeds[i]);
        for (int s = 0; s < job->count; ++s) {
            if (job->stages[s].alive) emuru_process_terminate(&job->stages[s].proc);
            stage_finish(&job->stages[s]);
        }
        if (carry.token) emuru_object_close(carry.token);
        job->used = 0;
    }
    return status;
}

/* Prints output of background jobs and reaps finished ones. */
static int service_jobs(void) {
    int printed = 0;
    for (int i = 0; i < MAX_JOBS; ++i) {
        job_t *j = &jobs[i];
        if (!j->used || !j->count) continue;
        stage_t *last = &j->stages[j->count - 1];
        char buf[1024];
        if (last->proc.output.token) {
            long r = emuru_pipe_read(last->proc.output, buf, sizeof(buf));
            if (r > 0) { fwrite(buf, 1, (size_t)r, stdout); fflush(stdout); printed = 1; }
            else if (r == EMURU_EPIPE) { emuru_object_close(last->proc.output.token); last->proc.output.token = 0; }
        }
        int alive = 0;
        for (int s = 0; s < j->count; ++s) {
            stage_t *st = &j->stages[s];
            if (st->alive && !process_alive(st->proc.pid)) stage_finish(st);
            if (st->alive) alive = 1;
        }
        if (!alive && !last->proc.output.token) {
            printf("[%d]  Done  %s\n", j->id, j->text);
            fflush(stdout);
            j->used = 0;
            printed = 1;
        }
    }
    return printed;
}

static job_t *find_job(int id) {
    for (int i = 0; i < MAX_JOBS; ++i) if (jobs[i].used && jobs[i].id == id) return &jobs[i];
    return 0;
}

/* ---- builtins ----------------------------------------------------------------- */
static void set_cwd(const char *abs) {
    emuru_setenv("OLDPWD", cu_cwd());
    emuru_setenv("PWD", abs);
}

static int builtin_cd(cmd_t *c) {
    const char *target = c->argc > 1 ? c->argv[1] : (getenv("HOME") ? getenv("HOME") : "/home/system");
    if (!strcmp(target, "-") && getenv("OLDPWD")) target = getenv("OLDPWD");
    char abs[CU_PATH];
    if (cu_resolve(target, abs, sizeof(abs))) { errf("cd: path too long"); return 1; }
    int kind = cu_stat(abs, 0);
    if (kind != 1) { errf("cd: %s: %s", target, kind ? "not a directory" : "no such directory"); return 1; }
    set_cwd(abs);
    return 0;
}

static int builtin_export(cmd_t *c) {
    if (c->argc == 1) {
        char **e = emuru_environ();
        for (int i = 0; e && e[i]; ++i) outf("export %s\n", e[i]);
        return 0;
    }
    for (int i = 1; i < c->argc; ++i) {
        char *eq = strchr(c->argv[i], '=');
        if (eq) { *eq = 0; emuru_setenv(c->argv[i], eq + 1); *eq = '='; }
    }
    return 0;
}

static int builtin_unset(cmd_t *c) {
    for (int i = 1; i < c->argc; ++i) emuru_unsetenv(c->argv[i]);
    return 0;
}

static int builtin_history(cmd_t *c) {
    (void)c;
    for (int i = 0; i < history_count; ++i) outf("%5d  %s\n", i + 1, history[i]);
    return 0;
}

static int builtin_alias(cmd_t *c) {
    if (c->argc == 1) {
        for (int i = 0; i < alias_count; ++i) outf("alias %s='%s'\n", aliases[i].name, aliases[i].value);
        return 0;
    }
    for (int i = 1; i < c->argc; ++i) {
        char *eq = strchr(c->argv[i], '=');
        if (!eq) {
            int found = 0;
            for (int a = 0; a < alias_count; ++a)
                if (!strcmp(aliases[a].name, c->argv[i])) { outf("alias %s='%s'\n", aliases[a].name, aliases[a].value); found = 1; }
            if (!found) { errf("alias: %s: not found", c->argv[i]); return 1; }
            continue;
        }
        *eq = 0;
        int slot = -1;
        for (int a = 0; a < alias_count; ++a) if (!strcmp(aliases[a].name, c->argv[i])) slot = a;
        if (slot < 0 && alias_count < 64) slot = alias_count++;
        if (slot >= 0) {
            if (aliases[slot].name) free(aliases[slot].name);
            if (aliases[slot].value) free(aliases[slot].value);
            aliases[slot].name = strdup(c->argv[i]);
            aliases[slot].value = strdup(eq + 1);
        }
        *eq = '=';
    }
    return 0;
}

static int builtin_unalias(cmd_t *c) {
    for (int i = 1; i < c->argc; ++i)
        for (int a = 0; a < alias_count; ++a)
            if (!strcmp(aliases[a].name, c->argv[i])) {
                free(aliases[a].name);
                free(aliases[a].value);
                aliases[a] = aliases[--alias_count];
                break;
            }
    return 0;
}

static const char *builtin_names[] = {
    "cd", "export", "unset", "set", "exit", "history", "alias", "unalias", "type", "which", "test", "[",
    "true", "false", ":", "read", "kill", "jobs", "fg", "wait", "source", ".", "break", "continue", "clear",
    "help", "shift", "return", "cls", "login", "su", 0
};

static int is_builtin(const char *name) {
    for (int i = 0; builtin_names[i]; ++i) if (!strcmp(builtin_names[i], name)) return 1;
    return 0;
}

/* `ark` subcommands that read a password or change *this shell's* session or
 * elevation lease run inside the shell; every other `ark` subcommand is the
 * /system/bin/ark tool. */
static int is_session_ark(char **argv, int argc) {
    if (argc < 2 || strcmp(argv[0], "ark")) return 0;
    const char *s = argv[1];
    return !strcmp(s, "setup") || !strcmp(s, "login") || !strcmp(s, "elevate") || !strcmp(s, "drop") ||
           !strcmp(s, "passwd") || (!strcmp(s, "user") && argc > 2 && !strcmp(argv[2], "add"));
}

static int is_builtin_cmd(cmd_t *c) {
    return c->argc && (is_builtin(c->argv[0]) || is_session_ark(c->argv, c->argc));
}

static int test_eval(char **a, int n);
static int test_unary(const char *op, const char *arg) {
    char abs[CU_PATH];
    if (!strcmp(op, "-z")) return !*arg;
    if (!strcmp(op, "-n")) return *arg != 0;
    if (cu_resolve(arg, abs, sizeof(abs))) return 0;
    int kind = cu_stat(abs, 0);
    uint64_t size = 0;
    if (!strcmp(op, "-e")) return kind != 0;
    if (!strcmp(op, "-f")) return kind == 2;
    if (!strcmp(op, "-d")) return kind == 1;
    if (!strcmp(op, "-s")) return kind == 2 && (cu_stat(abs, &size), size > 0);
    if (!strcmp(op, "-r") || !strcmp(op, "-w")) return kind != 0;
    if (!strcmp(op, "-x")) return kind == 2 && (!strncmp(abs, "/system/bin/", 12) || !strncmp(abs, "/system/apps/", 13));
    return 0;
}
static int test_eval(char **a, int n) {
    if (n == 0) return 0;
    if (n == 1) return a[0][0] != 0;
    if (!strcmp(a[0], "!")) return !test_eval(a + 1, n - 1);
    if (n == 2) return test_unary(a[0], a[1]);
    for (int i = 0; i < n; ++i) {
        if (!strcmp(a[i], "-a") && i > 0 && i < n - 1) return test_eval(a, i) && test_eval(a + i + 1, n - i - 1);
        if (!strcmp(a[i], "-o") && i > 0 && i < n - 1) return test_eval(a, i) || test_eval(a + i + 1, n - i - 1);
    }
    if (n == 3) {
        const char *l = a[0], *op = a[1], *r = a[2];
        if (!strcmp(op, "=") || !strcmp(op, "==")) return !strcmp(l, r);
        if (!strcmp(op, "!=")) return strcmp(l, r) != 0;
        long x = atol(l), y = atol(r);
        if (!strcmp(op, "-eq")) return x == y;
        if (!strcmp(op, "-ne")) return x != y;
        if (!strcmp(op, "-lt")) return x < y;
        if (!strcmp(op, "-le")) return x <= y;
        if (!strcmp(op, "-gt")) return x > y;
        if (!strcmp(op, "-ge")) return x >= y;
    }
    if (n == 4 && !strcmp(a[0], "!")) return !test_eval(a + 1, 3);
    return 0;
}

static int builtin_type(cmd_t *c) {
    int status = 0;
    for (int i = 1; i < c->argc; ++i) {
        char abs[CU_PATH];
        int alias = 0;
        for (int a = 0; a < alias_count; ++a)
            if (!strcmp(aliases[a].name, c->argv[i])) { outf("%s is aliased to '%s'\n", c->argv[i], aliases[a].value); alias = 1; }
        if (alias) continue;
        if (is_builtin(c->argv[i])) outf("%s is a shell builtin\n", c->argv[i]);
        else if (find_in_path(c->argv[i], abs, sizeof(abs))) outf("%s is %s\n", c->argv[i], abs);
        else { errf("%s: not found", c->argv[i]); status = 1; }
    }
    return status;
}

static int builtin_kill(cmd_t *c) {
    int status = 0;
    for (int i = 1; i < c->argc; ++i) {
        const char *a = c->argv[i];
        if (a[0] == '-') continue;          /* signals: only termination exists */
        if (a[0] == '%') {
            job_t *j = find_job(atoi(a + 1));
            if (!j) { errf("kill: %s: no such job", a); status = 1; continue; }
            for (int s = 0; s < j->count; ++s)
                if (j->stages[s].alive) emuru_process_terminate(&j->stages[s].proc);
            continue;
        }
        uint64_t pid = (uint64_t)strtoull(a, 0, 10);
        int done = 0;
        for (int k = 0; k < MAX_JOBS && !done; ++k) {
            if (!jobs[k].used) continue;
            for (int s = 0; s < jobs[k].count; ++s)
                if (jobs[k].stages[s].alive && jobs[k].stages[s].proc.pid == pid) {
                    emuru_process_terminate(&jobs[k].stages[s].proc);
                    done = 1;
                    break;
                }
        }
        if (!done) {
            /* Not one of our jobs: ask the authority broker, which applies
             * the proc.terminate policy (same session, or owner elevated). */
            char reply[512];
            long r = emuru_ark_simple(ARK_TERMINATE, pid, 0, 0, reply, sizeof(reply));
            if (r < 0) {
                size_t len = strlen(reply);
                while (len && reply[len - 1] == '\n') reply[--len] = 0;
                errf("kill: %s: %s", a, reply[0] ? reply : "not permitted");
                status = 1;
            }
        }
    }
    return status;
}

static int run_file(const char *abs, char **args, int nargs);

static int builtin_source(cmd_t *c) {
    if (c->argc < 2) { errf("source: filename required"); return 2; }
    char abs[CU_PATH];
    if (!find_in_path(c->argv[1], abs, sizeof(abs)) && cu_resolve(c->argv[1], abs, sizeof(abs))) {
        errf("source: %s: not found", c->argv[1]);
        return 1;
    }
    return run_file(abs, c->argv + 1, c->argc - 1);
}

static int builtin_read(cmd_t *c) {
    const char *name = c->argc > 1 ? c->argv[c->argc - 1] : "REPLY";
    char line[512];
    size_t n = 0;
    unsigned char b;
    for (;;) {
        int r = input_poll(&b);
        if (r < 0) { if (!n) return 1; break; }
        if (r == 0) { service_jobs(); emuru_sleep_us(2000); continue; }
        if (b == '\r' || b == '\n') { if (interactive) sink_put(out_sink, "\r\n", 2); break; }
        if (b == 0x7f && n) { --n; if (interactive) sink_put(out_sink, "\b \b", 3); continue; }
        if (b >= 32 && n < sizeof(line) - 1) { line[n++] = (char)b; if (interactive) sink_put(out_sink, (char *)&b, 1); }
    }
    line[n] = 0;
    emuru_setenv(name, line);
    return 0;
}

/* Reads a line without echo (passwords). Ctrl-C or Ctrl-D cancels. */
static int read_secret(const char *prompt, char *out, size_t size) {
    outf("%s", prompt);
    size_t n = 0;
    unsigned char b;
    for (;;) {
        int r = input_poll(&b);
        if (r < 0) { out[0] = 0; return -1; }
        if (r == 0) { service_jobs(); emuru_sleep_us(2000); continue; }
        if (b == '\r' || b == '\n') break;
        if (b == 0x03 || b == 0x04) { memset(out, 0, size); outf("^C\n"); return -1; }
        if (b == 0x15) { n = 0; continue; }
        if (b == 0x7f) { if (n) --n; continue; }
        if (b >= 32 && n < size - 1) out[n++] = (char)b;
    }
    out[n] = 0;
    outf("\n");
    return 0;
}

static int ark_report(long r, const char *reply) {
    if (reply[0]) {
        if (r < 0) errf("%s", reply); else outf("%s", reply);
    } else if (r < 0) {
        errf("ark: denied (%ld)", r);
    }
    return r < 0 ? 1 : 0;
}

static void ark_adopt_user(const char *name) {
    char home[96];
    snprintf(home, sizeof(home), "/home/%s", name);
    emuru_setenv("USER", name);
    emuru_setenv("HOME", home);
    if (cu_stat(home, 0) == 1) { emuru_setenv("PWD", home); }
}

/* login NAME / su NAME / ark login NAME: this shell (and what it starts) now
 * acts for NAME. ark setup NAME: first boot, claim the machine. */
static int builtin_session(cmd_t *c) {
    const char *verb = c->argv[0];
    int ark = !strcmp(verb, "ark");
    const char *sub = ark ? c->argv[1] : verb;
    const char *arg = c->argc > (ark ? 2 : 1) ? c->argv[ark ? 2 : 1] : 0;
    char reply[1024] = "", pw[128], pw2[128];
    long r;
    if (!emuru_env()->ark) { errf("%s: this shell holds no ark capability", sub); return 126; }
    if (!strcmp(sub, "drop")) {
        r = emuru_ark_simple(ARK_DROP, 0, 0, 0, reply, sizeof(reply));
        return ark_report(r, reply);
    }
    if (!strcmp(sub, "elevate")) {
        uint64_t seconds = arg ? (uint64_t)strtoull(arg, 0, 10) : 0;
        if (read_secret("password: ", pw, sizeof(pw)) < 0) return 1;
        r = emuru_ark_call(ARK_ELEVATE, seconds, 0, pw, strlen(pw), 0, reply, sizeof(reply));
        memset(pw, 0, sizeof(pw));
        return ark_report(r, reply);
    }
    if (!strcmp(sub, "login") || !strcmp(sub, "su")) {
        if (!arg) { errf("usage: %s NAME", sub); return 2; }
        if (read_secret("password: ", pw, sizeof(pw)) < 0) return 1;
        r = emuru_ark_call(ARK_LOGIN, 0, arg, pw, strlen(pw), 0, reply, sizeof(reply));
        memset(pw, 0, sizeof(pw));
        if (r == 0) ark_adopt_user(arg);
        return ark_report(r, reply);
    }
    if (!strcmp(sub, "setup") || (!strcmp(sub, "user") && c->argc > 3)) {
        const char *name = !strcmp(sub, "setup") ? arg : c->argv[3];
        if (!name) { errf("usage: ark setup NAME | ark user add NAME"); return 2; }
        if (read_secret("new password: ", pw, sizeof(pw)) < 0) return 1;
        if (read_secret("again: ", pw2, sizeof(pw2)) < 0) { memset(pw, 0, sizeof(pw)); return 1; }
        if (strcmp(pw, pw2)) { memset(pw, 0, sizeof(pw)); memset(pw2, 0, sizeof(pw2)); errf("ark: passwords differ"); return 1; }
        r = emuru_ark_call(!strcmp(sub, "setup") ? ARK_SETUP : ARK_USER_ADD, 0, name, pw, strlen(pw), 0,
                           reply, sizeof(reply));
        memset(pw, 0, sizeof(pw)); memset(pw2, 0, sizeof(pw2));
        if (r == 0 && !strcmp(sub, "setup")) ark_adopt_user(name);
        return ark_report(r, reply);
    }
    if (!strcmp(sub, "user")) { errf("usage: ark user add NAME"); return 2; }
    if (!strcmp(sub, "passwd")) {
        /* Own password: old + new. Someone else's: the owner, elevated. */
        int self = !arg || !strcmp(arg, getenv("USER") ? getenv("USER") : "");
        pw[0] = 0;
        if (self && read_secret("current password: ", pw, sizeof(pw)) < 0) return 1;
        if (read_secret("new password: ", pw2, sizeof(pw2)) < 0) { memset(pw, 0, sizeof(pw)); return 1; }
        char again[128];
        if (read_secret("again: ", again, sizeof(again)) < 0 || strcmp(again, pw2)) {
            errf("ark: passwords differ");
            r = -22;
        } else {
            r = emuru_ark_call(ARK_PASSWD, 0, self ? "" : arg, pw, strlen(pw), pw2, reply, sizeof(reply));
        }
        memset(pw, 0, sizeof(pw)); memset(pw2, 0, sizeof(pw2)); memset(again, 0, sizeof(again));
        return r == -22 && !reply[0] ? 1 : ark_report(r, reply);
    }
    errf("%s: unknown session command", sub);
    return 2;
}

static int builtin_help(cmd_t *c) {
    (void)c;
    outf("\x1b[1memuru sh\x1b[0m - one shell for every terminal\n\n");
    outf("builtins:  ");
    for (int i = 0; builtin_names[i]; ++i) outf("%s ", builtin_names[i]);
    outf("\n\ntools in /system/bin:\n");
    cu_entry *list;
    int n = cu_list("/system/bin", &list);
    int col = 0;
    for (int i = 0; i < n; ++i) {
        if (list[i].dir) continue;
        int w = (int)strlen(list[i].name) + 2;
        if (col + w > cu_columns() - 2) { outf("\n"); col = 0; }
        outf("%s  ", list[i].name);
        col += w;
    }
    if (n > 0) free(list);
    outf("\n\nlanguage:  a | b   a > f   a >> f   a < f   a && b   a || b   a ; b   a &\n");
    outf("           $VAR  ${VAR:-d}  $(cmd)  $((1+2))  globs  if/for/while  alias\n");
    outf("keys:      Tab complete  Up/Down history  Ctrl-A/E/K/U/W/L  Ctrl-C stop  Ctrl-D exit\n");
    return 0;
}

static int run_builtin(cmd_t *c) {
    const char *name = c->argv[0];
    for (int a = 0; a < c->assigns; ++a) emuru_setenv(c->assign_name[a], c->assign_value[a]);
    if (!strcmp(name, "cd")) return builtin_cd(c);
    if (!strcmp(name, "export")) return builtin_export(c);
    if (!strcmp(name, "unset")) return builtin_unset(c);
    if (!strcmp(name, "set")) {
        if (c->argc == 1) { char **e = emuru_environ(); for (int i = 0; e && e[i]; ++i) outf("%s\n", e[i]); return 0; }
        positional_count = 1;
        for (int i = 1; i < c->argc && positional_count < 16; ++i) positional[positional_count++] = strdup(c->argv[i]);
        return 0;
    }
    if (!strcmp(name, "exit")) { exit_requested = 1; exit_code = c->argc > 1 ? atoi(c->argv[1]) : last_status; return exit_code; }
    if (!strcmp(name, "history")) return builtin_history(c);
    if (!strcmp(name, "alias")) return builtin_alias(c);
    if (!strcmp(name, "unalias")) return builtin_unalias(c);
    if (!strcmp(name, "type") || !strcmp(name, "which")) return builtin_type(c);
    if (!strcmp(name, "true") || !strcmp(name, ":")) return 0;
    if (!strcmp(name, "false")) return 1;
    if (!strcmp(name, "test") || !strcmp(name, "[")) {
        int n = c->argc - 1;
        if (!strcmp(name, "[")) {
            if (n < 1 || strcmp(c->argv[c->argc - 1], "]")) { errf("[: missing ]"); return 2; }
            --n;
        }
        return test_eval(c->argv + 1, n) ? 0 : 1;
    }
    if (!strcmp(name, "read")) return builtin_read(c);
    if (!strcmp(name, "kill")) return builtin_kill(c);
    if (!strcmp(name, "login") || !strcmp(name, "su") || is_session_ark(c->argv, c->argc)) return builtin_session(c);
    if (!strcmp(name, "jobs")) {
        for (int i = 0; i < MAX_JOBS; ++i)
            if (jobs[i].used) outf("[%d]  Running  %s\n", jobs[i].id, jobs[i].text);
        return 0;
    }
    if (!strcmp(name, "fg") || !strcmp(name, "wait")) {
        for (;;) {
            int any = 0;
            for (int i = 0; i < MAX_JOBS; ++i) if (jobs[i].used) any = 1;
            if (!any) return 0;
            service_jobs();
            unsigned char b;
            if (input_poll(&b) > 0 && b == 3) {
                for (int i = 0; i < MAX_JOBS; ++i)
                    if (jobs[i].used)
                        for (int s = 0; s < jobs[i].count; ++s)
                            if (jobs[i].stages[s].alive) emuru_process_terminate(&jobs[i].stages[s].proc);
            }
            emuru_sleep_us(5000);
        }
    }
    if (!strcmp(name, "source") || !strcmp(name, ".")) return builtin_source(c);
    if (!strcmp(name, "break")) { if (loop_depth) loop_signal = 1; return 0; }
    if (!strcmp(name, "continue")) { if (loop_depth) loop_signal = 2; return 0; }
    if (!strcmp(name, "return")) { exit_requested = script_depth <= 1 && 0; return c->argc > 1 ? atoi(c->argv[1]) : last_status; }
    if (!strcmp(name, "clear") || !strcmp(name, "cls")) { outf("\x1b[2J\x1b[H"); return 0; }
    if (!strcmp(name, "help")) return builtin_help(c);
    if (!strcmp(name, "shift")) {
        if (positional_count > 1) {
            free(positional[1]);
            for (int i = 1; i < positional_count - 1; ++i) positional[i] = positional[i + 1];
            positional_count--;
        }
        return 0;
    }
    return 127;
}

/* ---- executing token ranges --------------------------------------------------- */
static int run_range(const tok *t, int from, int to);

static int run_simple(const tok *t, int from, int to, int background) {
    /* Split on pipes. */
    int starts[MAX_STAGES + 1], count = 0;
    starts[0] = from;
    for (int i = from; i < to; ++i)
        if (t[i].kind == T_PIPE && count < MAX_STAGES - 1) starts[++count] = i + 1;
    count++;
    starts[count] = to + 1;
    cmd_t cmds[MAX_STAGES];
    int built = 0, bad = 0;
    for (int i = 0; i < count; ++i) {
        int end = starts[i + 1] - 1;
        if (i == count - 1) end = to;
        if (build_cmd(t, starts[i], end, &cmds[i])) { bad = 1; break; }
        ++built;
    }
    int status = 2;
    if (!bad) {
        /* a lone assignment with no command sets shell variables */
        if (count == 1 && !cmds[0].argc) {
            for (int a = 0; a < cmds[0].assigns; ++a) emuru_setenv(cmds[0].assign_name[a], cmds[0].assign_value[a]);
            status = 0;
        } else {
            char text[96] = "";
            for (int i = from; i < to && strlen(text) < sizeof(text) - 12; ++i) {
                if (t[i].kind == T_WORD) { emuru_strlcat(text, t[i].text, sizeof(text)); emuru_strlcat(text, " ", sizeof(text)); }
                else if (t[i].kind == T_PIPE) emuru_strlcat(text, "| ", sizeof(text));
                else if (t[i].kind == T_GT || t[i].kind == T_GTGT) emuru_strlcat(text, "> ", sizeof(text));
            }
            if (count == 1 && cmds[0].argc && is_builtin_cmd(&cmds[0]) && !cmds[0].out_file && !background) {
                status = run_builtin(&cmds[0]);
            } else {
                status = run_pipeline(cmds, count, background, text);
            }
        }
    }
    for (int i = 0; i < built; ++i) cmd_free(&cmds[i]);
    return status;
}

static int run_item(const tok *t, int *pi, int to) {
    int i = *pi;
    int end = item_end(t, i, to);
    int status = 0;
    int negate = 0;
    while (i < end && is_kw(&t[i], "!")) { negate = !negate; ++i; }
    if (i >= end) { *pi = end; return 0; }
    if (is_compound_start(t, i)) {
        const char *kw = t[i].text;
        if (!strcmp(kw, "if")) {
            int pos = i + 1;
            int done = 0;
            status = 0;
            for (;;) {
                int then = find_kw(t, pos, end, "then", 0, 0, i);
                if (then < 0) { errf("syntax error: missing 'then'"); status = 2; break; }
                int cond_status = run_range(t, pos, then);
                int alt = find_kw(t, then + 1, end, "elif", "else", "fi", i);
                if (alt < 0) alt = end - 1;
                if (cond_status == 0 && !done) {
                    status = run_range(t, then + 1, alt);
                    done = 1;
                }
                if (is_kw(&t[alt], "elif")) { pos = alt + 1; continue; }
                if (is_kw(&t[alt], "else")) {
                    int fi = end - 1;
                    if (!done) status = run_range(t, alt + 1, fi);
                }
                if (!done && !is_kw(&t[alt], "else")) status = 0;
                break;
            }
        } else if (!strcmp(kw, "for")) {
            int pos = i + 1;
            const char *var = pos < end && t[pos].kind == T_WORD ? t[pos].text : "i";
            int do_at = find_kw(t, pos, end, "do", 0, 0, i);
            if (do_at < 0) { errf("syntax error: missing 'do'"); *pi = end; return 2; }
            flist items = { 0 };
            int in_at = -1;
            for (int k = pos; k < do_at; ++k) if (is_kw(&t[k], "in")) { in_at = k; break; }
            if (in_at >= 0) {
                for (int k = in_at + 1; k < do_at; ++k)
                    if (t[k].kind == T_WORD) expand_word(t[k].text, &items);
            } else {
                for (int k = 1; k < positional_count; ++k) fl_add(&items, strdup(positional[k]));
            }
            int done_at = end - 1;
            loop_depth++;
            status = 0;
            for (int k = 0; k < items.n && !exit_requested; ++k) {
                emuru_setenv(var, items.v[k]);
                status = run_range(t, do_at + 1, done_at);
                if (loop_signal == 1) { loop_signal = 0; break; }
                if (loop_signal == 2) loop_signal = 0;
            }
            loop_depth--;
            fl_free(&items);
        } else {  /* while / until */
            int until = !strcmp(kw, "until");
            int do_at = find_kw(t, i + 1, end, "do", 0, 0, i);
            if (do_at < 0) { errf("syntax error: missing 'do'"); *pi = end; return 2; }
            int done_at = end - 1;
            loop_depth++;
            status = 0;
            for (long guard = 0; guard < 10000000 && !exit_requested; ++guard) {
                int c = run_range(t, i + 1, do_at);
                if ((c == 0) == until) break;
                status = run_range(t, do_at + 1, done_at);
                if (loop_signal == 1) { loop_signal = 0; break; }
                if (loop_signal == 2) loop_signal = 0;
            }
            loop_depth--;
        }
        *pi = end;
    } else {
        int background = end < to && t[end].kind == T_AMP;
        status = run_simple(t, i, end, background);
        *pi = end;
        if (background) *pi = end + 1;
    }
    last_status = negate ? !status : status;
    return last_status;
}

static int run_range(const tok *t, int from, int to) {
    int status = last_status;
    int i = from;
    while (i < to && !exit_requested && !loop_signal) {
        while (i < to && (t[i].kind == T_SEMI || t[i].kind == T_NL)) ++i;
        if (i >= to) break;
        status = run_item(t, &i, to);
        while (i < to && !exit_requested && !loop_signal && (t[i].kind == T_ANDAND || t[i].kind == T_OROR)) {
            int and = t[i].kind == T_ANDAND;
            ++i;
            while (i < to && t[i].kind == T_NL) ++i;
            if (i >= to) break;
            if (and ? status == 0 : status != 0) status = run_item(t, &i, to);
            else i = item_end(t, i, to);
        }
    }
    return status;
}

static int run_text(const char *text) {
    toklist l;
    tokenize(text, &l);
    int status = run_range(l.v, 0, l.n);
    tok_free(&l);
    last_status = status;
    return status;
}

static char *run_capture(const char *text) {
    sink_t capture = { 0 };
    capture.capture = 1;
    sink_t *saved = out_sink;
    out_sink = &capture;
    int saved_status = last_status;
    run_text(text);
    out_sink = saved;
    last_status = saved_status;
    if (!capture.buf) return strdup("");
    while (capture.n && (capture.buf[capture.n - 1] == '\n' || capture.buf[capture.n - 1] == '\r')) capture.buf[--capture.n] = 0;
    return capture.buf;
}

static int run_file(const char *abs, char **args, int nargs) {
    size_t length;
    char *text = cu_read_file(abs, &length);
    if (!text) { errf("%s: cannot read", abs); return 127; }
    char *saved_pos[16];
    int saved_count = positional_count;
    memcpy(saved_pos, positional, sizeof(saved_pos));
    positional_count = 0;
    positional[positional_count++] = strdup(abs);
    for (int i = 1; i < nargs && positional_count < 16; ++i) positional[positional_count++] = strdup(args[i]);
    char saved_name[CU_PATH];
    emuru_strlcpy(saved_name, script_name, sizeof(saved_name));
    emuru_strlcpy(script_name, abs, sizeof(script_name));
    script_depth++;
    char *body = text;
    if (body[0] == '#' && body[1] == '!') { while (*body && *body != '\n') ++body; }
    int status = run_text(body);
    script_depth--;
    emuru_strlcpy(script_name, saved_name, sizeof(script_name));
    for (int i = 1; i < positional_count; ++i) free(positional[i]);
    free(positional[0]);
    memcpy(positional, saved_pos, sizeof(saved_pos));
    positional_count = saved_count;
    free(text);
    return status;
}

/* ---- line editor ---------------------------------------------------------------- */
static char edit[LINE_MAX_BYTES];
static int edit_len, edit_pos;
static int prompt_visible;
static char prompt_text[256];

static void build_prompt(void) {
    const char *ps1 = getenv("PS1");
    char cwd[CU_PATH];
    const char *dir = cu_cwd();
    const char *home = getenv("HOME");
    if (home && !strncmp(dir, home, strlen(home)) && (dir[strlen(home)] == 0 || dir[strlen(home)] == '/') && strcmp(home, "/"))
        snprintf(cwd, sizeof(cwd), "~%s", dir + strlen(home));
    else emuru_strlcpy(cwd, dir, sizeof(cwd));
    if (ps1 && *ps1) {
        size_t n = 0;
        prompt_visible = 0;
        for (const char *p = ps1; *p && n < sizeof(prompt_text) - 32; ++p) {
            if (*p == '\\' && p[1] == 'w') { n += (size_t)snprintf(prompt_text + n, sizeof(prompt_text) - n, "%s", cwd); prompt_visible += (int)strlen(cwd); ++p; }
            else if (*p == '\\' && p[1] == 'u') { const char *u = getenv("USER"); u = u ? u : "system"; n += (size_t)snprintf(prompt_text + n, sizeof(prompt_text) - n, "%s", u); prompt_visible += (int)strlen(u); ++p; }
            else if (*p == '\\' && p[1] == '$') { prompt_text[n++] = '$'; prompt_visible++; ++p; }
            else { prompt_text[n++] = *p; prompt_visible++; }
        }
        prompt_text[n] = 0;
        return;
    }
    const char *mark = last_status ? "\x1b[31m" : "\x1b[32m";
    snprintf(prompt_text, sizeof(prompt_text), "\x1b[1;35memuru\x1b[0m \x1b[1;34m%s\x1b[0m %s$\x1b[0m ", cwd, mark);
    prompt_visible = 6 + (int)strlen(cwd) + 3;
}

/* Typing `emuru` makes the word glow: a band of light runs through it in
 * violet while it is the command on the line. Returns its length or 0. */
static int glow_length(void) {
    if (edit_len < 5 || strncmp(edit, "emuru", 5) || (edit_len > 5 && edit[5] != ' ')) return 0;
    return cu_tty() || getenv("COLORTERM") ? 5 : 0;
}

static int glow_write(char *out, size_t room, int count) {
    float phase = (float)(emuru_time_us() % 100000000ull) / 1000000.0f * 3.2f;
    int n = 0;
    for (int i = 0; i < count && n + 40 < (int)room; ++i) {
        float t = 0.5f + 0.5f * sinf(phase - i * 0.9f);
        t = t * t * t;
        int r = (int)(157 + (246 - 157) * t), g = (int)(123 + (240 - 123) * t), b = (int)(255 + (255 - 255) * t);
        n += snprintf(out + n, room - (size_t)n, "\x1b[1;38;2;%d;%d;%dm%c", r, g, b, "emuru"[i]);
    }
    n += snprintf(out + n, room - (size_t)n, "\x1b[0m");
    return n;
}

static void redraw_line(void) {
    char out[LINE_MAX_BYTES + 400];
    int cols = cu_columns();
    int room = cols - prompt_visible - 1;
    if (room < 8) room = 8;
    int start = 0;
    if (edit_pos > room - 1) start = edit_pos - (room - 1);
    int shown = edit_len - start;
    if (shown > room) shown = room;
    int n = snprintf(out, sizeof(out), "\r%s", prompt_text);
    int glow = start == 0 ? glow_length() : 0;
    if (glow > shown) glow = shown;
    if (glow) n += glow_write(out + n, sizeof(out) - (size_t)n, glow);
    memcpy(out + n, edit + start + glow, (size_t)(shown - glow));
    n += shown - glow;
    n += snprintf(out + n, sizeof(out) - (size_t)n, "\x1b[K");
    int back = start + shown - edit_pos;
    if (back > 0) n += snprintf(out + n, sizeof(out) - (size_t)n, "\x1b[%dD", back);
    fwrite(out, 1, (size_t)n, stdout);
    fflush(stdout);
}

static void history_add(const char *line) {
    if (!*line) return;
    if (history_count && !strcmp(history[history_count - 1], line)) return;
    if (history_count == HISTORY_MAX) {
        free(history[0]);
        memmove(history, history + 1, sizeof(char *) * (HISTORY_MAX - 1));
        history_count--;
    }
    history[history_count++] = strdup(line);
    const char *home = getenv("HOME");
    char path[CU_PATH];
    cu_join(path, sizeof(path), home ? home : "/home/system", ".sh_history");
    char entry[LINE_MAX_BYTES + 2];
    snprintf(entry, sizeof(entry), "%s\n", line);
    cu_write_file(path, entry, strlen(entry), 1);
}

static void history_load(void) {
    const char *home = getenv("HOME");
    char path[CU_PATH];
    cu_join(path, sizeof(path), home ? home : "/home/system", ".sh_history");
    size_t length;
    char *text = cu_read_file(path, &length);
    if (!text) return;
    char *line = text;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (*line && history_count < HISTORY_MAX) {
            if (history_count == HISTORY_MAX - 1) { free(history[0]); memmove(history, history + 1, sizeof(char *) * (HISTORY_MAX - 1)); history_count--; }
            history[history_count++] = strdup(line);
        }
        if (!nl) break;
        line = nl + 1;
    }
    free(text);
}

static int compare_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void complete_line(void) {
    /* word under the cursor */
    int start = edit_pos;
    while (start > 0 && edit[start - 1] != ' ' && edit[start - 1] != '|' && edit[start - 1] != ';') --start;
    char word[CU_PATH];
    int wl = edit_pos - start;
    if (wl >= (int)sizeof(word)) return;
    memcpy(word, edit + start, (size_t)wl);
    word[wl] = 0;
    int first = 1;
    for (int i = 0; i < start; ++i) if (edit[i] != ' ') first = 0;
    for (int i = start - 1; i >= 0; --i) {
        if (edit[i] == ' ') continue;
        if (edit[i] == '|' || edit[i] == ';') first = 1;
        break;
    }
    flist matches = { 0 };
    char dirpart[CU_PATH] = "";
    const char *slash = strrchr(word, '/');
    const char *prefix = slash ? slash + 1 : word;
    if (slash) { size_t k = (size_t)(slash - word) + 1; memcpy(dirpart, word, k); dirpart[k] = 0; }
    if (first && !slash) {
        for (int i = 0; builtin_names[i]; ++i)
            if (!strncmp(builtin_names[i], word, (size_t)wl)) fl_add(&matches, strdup(builtin_names[i]));
        for (int i = 0; i < alias_count; ++i)
            if (!strncmp(aliases[i].name, word, (size_t)wl)) fl_add(&matches, strdup(aliases[i].name));
        const char *path = getenv("PATH");
        if (!path) path = "/system/bin:/system/apps";
        char dir[CU_PATH];
        while (*path) {
            size_t n = strcspn(path, ":");
            if (n && n < sizeof(dir)) {
                memcpy(dir, path, n);
                dir[n] = 0;
                cu_entry *list;
                int count = cu_list(dir, &list);
                for (int i = 0; i < count; ++i)
                    if (!list[i].dir && !strncmp(list[i].name, word, (size_t)wl)) fl_add(&matches, strdup(list[i].name));
                if (count > 0) free(list);
            }
            path += n;
            if (*path == ':') ++path;
        }
    } else {
        char real[CU_PATH];
        if (cu_resolve(dirpart[0] ? dirpart : ".", real, sizeof(real))) { fl_free(&matches); return; }
        cu_entry *list;
        int count = cu_list(real, &list);
        size_t pl = strlen(prefix);
        for (int i = 0; i < count; ++i) {
            if (list[i].name[0] == '.' && prefix[0] != '.') continue;
            if (strncmp(list[i].name, prefix, pl)) continue;
            char item[CU_PATH];
            snprintf(item, sizeof(item), "%s%s%s", dirpart, list[i].name, list[i].dir ? "/" : "");
            fl_add(&matches, strdup(item));
        }
        if (count > 0) free(list);
    }
    if (!matches.n) { fl_free(&matches); return; }
    qsort(matches.v, (size_t)matches.n, sizeof(char *), compare_names);
    /* de-duplicate */
    int m = 0;
    for (int i = 0; i < matches.n; ++i) {
        if (m && !strcmp(matches.v[m - 1], matches.v[i])) { free(matches.v[i]); continue; }
        matches.v[m++] = matches.v[i];
    }
    matches.n = m;
    /* longest common prefix */
    char common[CU_PATH];
    emuru_strlcpy(common, matches.v[0], sizeof(common));
    for (int i = 1; i < matches.n; ++i) {
        int k = 0;
        while (common[k] && common[k] == matches.v[i][k]) ++k;
        common[k] = 0;
    }
    const char *base = first && !slash ? word : word;
    int add_space = matches.n == 1 && common[strlen(common) - 1] != '/';
    if ((int)strlen(common) > (int)strlen(base) || matches.n == 1) {
        int replace = wl;
        memmove(edit + start + strlen(common) + (add_space ? 1 : 0), edit + edit_pos, (size_t)(edit_len - edit_pos));
        memcpy(edit + start, common, strlen(common));
        if (add_space) edit[start + (int)strlen(common)] = ' ';
        edit_len += (int)strlen(common) + (add_space ? 1 : 0) - replace;
        edit_pos = start + (int)strlen(common) + (add_space ? 1 : 0);
        edit[edit_len] = 0;
    } else {
        sink_put(&terminal_sink, "\r\n", 2);
        int widest = 0;
        for (int i = 0; i < matches.n; ++i) if ((int)strlen(matches.v[i]) > widest) widest = (int)strlen(matches.v[i]);
        int per = cu_columns() / (widest + 2);
        if (per < 1) per = 1;
        for (int i = 0; i < matches.n; ++i) {
            printf("%-*s", widest + 2, matches.v[i]);
            if ((i + 1) % per == 0 || i + 1 == matches.n) printf("\r\n");
        }
        fflush(stdout);
    }
    fl_free(&matches);
}

/* Reads one line. Returns 1 with the line in edit[], 0 on end of input. */
static int read_line_interactive(const char *prompt_override) {
    edit_len = edit_pos = 0;
    edit[0] = 0;
    if (prompt_override) {
        emuru_strlcpy(prompt_text, prompt_override, sizeof(prompt_text));
        prompt_visible = (int)strlen(prompt_override);
    } else {
        build_prompt();
    }
    redraw_line();
    int hist = history_count;
    char saved_line[LINE_MAX_BYTES] = "";
    int esc = 0;
    char csi[16];
    int csi_len = 0;
    for (;;) {
        unsigned char b;
        int r = input_poll(&b);
        if (r < 0) return 0;
        if (r == 0) {
            if (service_jobs()) redraw_line();
            if (glow_length()) {
                /* Keep the light moving: short waits while the word glows. */
                const emuru_environment *env = emuru_env();
                if (env->stdin_pipe) emuru_pipe_wait((emuru_pipe){ env->stdin_pipe }, 45000);
                else emuru_sleep_us(45000);
                redraw_line();
                continue;
            }
            prompt_wait();
            continue;
        }
        idle_reset();
        if (esc == 1) {
            if (b == '[' || b == 'O') { esc = 2; csi_len = 0; continue; }
            esc = 0;
        } else if (esc == 2) {
            if ((b >= '0' && b <= '9') || b == ';') { if (csi_len < 14) csi[csi_len++] = (char)b; continue; }
            csi[csi_len] = 0;
            esc = 0;
            int changed = 1;
            switch (b) {
            case 'A':
                if (hist > 0) {
                    if (hist == history_count) emuru_strlcpy(saved_line, edit, sizeof(saved_line));
                    hist--;
                    emuru_strlcpy(edit, history[hist], sizeof(edit));
                    edit_len = edit_pos = (int)strlen(edit);
                }
                break;
            case 'B':
                if (hist < history_count) {
                    hist++;
                    emuru_strlcpy(edit, hist == history_count ? saved_line : history[hist], sizeof(edit));
                    edit_len = edit_pos = (int)strlen(edit);
                }
                break;
            case 'C': if (edit_pos < edit_len) edit_pos++; break;
            case 'D': if (edit_pos) edit_pos--; break;
            case 'H': edit_pos = 0; break;
            case 'F': edit_pos = edit_len; break;
            case '~':
                if (csi[0] == '3' && edit_pos < edit_len) {
                    memmove(edit + edit_pos, edit + edit_pos + 1, (size_t)(edit_len - edit_pos));
                    edit_len--;
                } else if (csi[0] == '1' || csi[0] == '7') edit_pos = 0;
                else if (csi[0] == '4' || csi[0] == '8') edit_pos = edit_len;
                break;
            case 't':
                if (!strncmp(csi, "8;", 2)) {
                    int rows_reported = atoi(csi + 2);
                    const char *semi = strchr(csi + 2, ';');
                    int c = semi ? atoi(semi + 1) : 0;
                    char text[16];
                    if (c > 10) { snprintf(text, sizeof(text), "%d", c); emuru_setenv("COLUMNS", text); }
                    if (rows_reported > 4) { snprintf(text, sizeof(text), "%d", rows_reported); emuru_setenv("LINES", text); }
                }
                break;
            default: changed = 0;
            }
            if (changed) redraw_line();
            continue;
        }
        if (b == 0x1b) { esc = 1; continue; }
        if (b == '\r' || b == '\n') {
            fwrite("\r\n", 1, 2, stdout);
            fflush(stdout);
            return 1;
        }
        switch (b) {
        case 0x7f: case 8:
            if (edit_pos) { memmove(edit + edit_pos - 1, edit + edit_pos, (size_t)(edit_len - edit_pos + 1)); edit_pos--; edit_len--; }
            break;
        case 1: edit_pos = 0; break;
        case 5: edit_pos = edit_len; break;
        case 11: edit_len = edit_pos; edit[edit_len] = 0; break;
        case 21: memmove(edit, edit + edit_pos, (size_t)(edit_len - edit_pos + 1)); edit_len -= edit_pos; edit_pos = 0; break;
        case 23: {
            int s = edit_pos;
            while (s > 0 && edit[s - 1] == ' ') --s;
            while (s > 0 && edit[s - 1] != ' ') --s;
            memmove(edit + s, edit + edit_pos, (size_t)(edit_len - edit_pos + 1));
            edit_len -= edit_pos - s;
            edit_pos = s;
            break;
        }
        case 12: fwrite("\x1b[2J\x1b[H", 1, 7, stdout); break;
        case 3:
            fwrite("^C\r\n", 1, 4, stdout);
            edit_len = edit_pos = 0;
            edit[0] = 0;
            build_prompt();
            last_status = 130;
            break;
        case 4:
            if (!edit_len) { fwrite("exit\r\n", 1, 6, stdout); fflush(stdout); return 0; }
            if (edit_pos < edit_len) { memmove(edit + edit_pos, edit + edit_pos + 1, (size_t)(edit_len - edit_pos)); edit_len--; }
            break;
        case '\t': complete_line(); break;
        default:
            if (b >= 32 && edit_len < LINE_MAX_BYTES - 2) {
                memmove(edit + edit_pos + 1, edit + edit_pos, (size_t)(edit_len - edit_pos + 1));
                edit[edit_pos++] = (char)b;
                edit_len++;
            }
        }
        edit[edit_len] = 0;
        redraw_line();
    }
}

/* A command line is incomplete while a quote is open, an operator trails, or
 * a compound command lacks its closing keyword. */
static int line_incomplete(const char *text) {
    toklist l;
    tokenize(text, &l);
    int incomplete = l.incomplete;
    if (!incomplete && l.n) {
        int k = l.v[l.n - 1].kind;
        if (k == T_PIPE || k == T_ANDAND || k == T_OROR) incomplete = 1;
        int depth = 0;
        for (int i = 0; i < l.n; ++i) {
            if (l.v[i].kind != T_WORD || !cmd_pos(l.v, i, 0)) continue;
            const char *w = l.v[i].text;
            if (!strcmp(w, "if") || !strcmp(w, "for") || !strcmp(w, "while") || !strcmp(w, "until")) ++depth;
            else if (!strcmp(w, "fi") || !strcmp(w, "done")) --depth;
        }
        if (depth > 0) incomplete = 1;
    }
    tok_free(&l);
    return incomplete;
}

static void interactive_loop(void) {
    history_load();
    printf("\x1b[1memuru\x1b[0m sh  \x1b[2mtype 'help' for commands, Tab completes\x1b[0m\r\n");
    fflush(stdout);
    char *text = 0;
    size_t cap = 0;
    while (!exit_requested) {
        service_jobs();
        if (!read_line_interactive(0)) break;
        size_t len = strlen(edit);
        if (len + 1 > cap) { cap = len + 2048; text = realloc(text, cap); }
        memcpy(text, edit, len + 1);
        int ok = 1;
        while (line_incomplete(text)) {
            if (!read_line_interactive("\x1b[2m> \x1b[0m")) { ok = 0; break; }
            size_t add = strlen(edit);
            if (strlen(text) + add + 2 > cap) { cap = strlen(text) + add + 2048; text = realloc(text, cap); }
            strcat(text, "\n");
            strcat(text, edit);
        }
        if (!ok) break;
        char *p = text;
        while (*p == ' ') ++p;
        if (!*p) continue;
        if (*p != '!' || p[1] != '!') history_add(text);
        run_text(text);
    }
    free(text);
}

static int stream_loop(FILE *f) {
    char *line = 0;
    size_t cap = 0;
    char *text = 0;
    size_t used = 0;
    int status = 0;
    long n;
    while (!exit_requested && (n = cu_read_line(&line, &cap, f)) >= 0) {
        text = realloc(text, used + (size_t)n + 1);
        memcpy(text + used, line, (size_t)n + 1);
        used += (size_t)n;
        if (line_incomplete(text)) continue;
        status = run_text(text);
        used = 0;
        free(text);
        text = 0;
    }
    if (text && used) status = run_text(text);
    free(text);
    free(line);
    return status;
}

int main(int argc, char **argv) {
    const char *tty = getenv("EMURU_TTY");
    host_is_tty = tty && tty[0] == '1';
    interactive = host_is_tty && emuru_env()->stdin_pipe != 0;
    if (!getenv("PWD")) emuru_setenv("PWD", "/home/system");
    if (!getenv("HOME")) emuru_setenv("HOME", "/home/system");
    if (!getenv("PATH")) emuru_setenv("PATH", "/system/bin:/system/apps");
    if (!getenv("USER")) emuru_setenv("USER", "system");
    if (!getenv("SHELL")) emuru_setenv("SHELL", "/system/bin/sh");
    if (!getenv("TERM")) emuru_setenv("TERM", "emuru-256color");
    positional[0] = script_name;
    positional_count = 1;
    terminal_sink.capture = 0;
    /* Familiar names for the authority commands. */
    static const char *defaults[][2] = {
        { "shutdown", "power off" }, { "reboot", "power reboot" }, { "lock", "ark lock" },
        { "unlock", "ark unlock" }, { "users", "ark users" }, { "sudo", "ark elevate" },
        { "selftest", "sh /system/share/selftest.sh" },
    };
    for (size_t k = 0; k < sizeof(defaults) / sizeof(defaults[0]) && alias_count < 64; ++k) {
        aliases[alias_count].name = strdup(defaults[k][0]);
        aliases[alias_count].value = strdup(defaults[k][1]);
        alias_count++;
    }

    int status = 0;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "--help")) {
        puts("usage: sh [-c command | script [args...]]\n"
             "  With no arguments sh is interactive on a terminal and reads\n"
             "  commands from standard input otherwise.");
        return 0;
    }
    if (i < argc && !strcmp(argv[i], "-c")) {
        if (i + 1 >= argc) { cu_error("sh", "-c requires a command"); return 2; }
        for (int k = i + 2; k < argc && positional_count < 16; ++k) positional[positional_count++] = strdup(argv[k]);
        status = run_text(argv[i + 1]);
    } else if (i < argc) {
        char abs[CU_PATH];
        if (cu_resolve(argv[i], abs, sizeof(abs)) || cu_stat(abs, 0) != 2) { cu_error("sh", "%s: no such file", argv[i]); return 127; }
        status = run_file(abs, argv + i, argc - i);
    } else if (interactive) {
        interactive_loop();
        status = exit_requested ? exit_code : last_status;
    } else {
        status = stream_loop(stdin);
    }
    if (exit_requested) status = exit_code;
    /* Anything still running belongs to us: end it with the shell. */
    for (int j = 0; j < MAX_JOBS; ++j) {
        if (!jobs[j].used) continue;
        for (int s = 0; s < jobs[j].count; ++s)
            if (jobs[j].stages[s].alive) { emuru_process_terminate(&jobs[j].stages[s].proc); stage_finish(&jobs[j].stages[s]); }
    }
    return status;
}
