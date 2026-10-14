/* Edit — a programmer's text editor for ObjectFS.
 *
 * Line numbers, syntax highlighting for C and shell scripts, keyboard and
 * mouse selection, undo/redo, incremental search (Ctrl+F), auto-indent and
 * the clipboard object every app shares (/home/system/.clipboard). Files are
 * opened and saved through the root namespace capability the app was granted;
 * closing with unsaved changes asks first.
 *
 * Keys: Ctrl+O open, Ctrl+S save, Ctrl+Shift+S save as, Ctrl+N new,
 *       Ctrl+F find (Enter / Shift+Enter / F3 next/previous), Ctrl+G go to line,
 *       Ctrl+Z / Ctrl+Y undo/redo, Ctrl+A/C/X/V, Ctrl+D duplicate line,
 *       Ctrl+/ toggle comment, Tab / Shift+Tab indent, Ctrl+= / Ctrl+- zoom.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <emuru/object.h>
#include "kit.h"

#define TOP_H 40
#define FIND_H 40
#define STATUS_H 26
#define SCROLL_W 12
#define TAB_COLS 4
#define CLIPBOARD "/home/system/.clipboard"
#define DOCS "/home/system/Documents"
#define KEY_F3 61                      /* evdev */

static ui_app app;

/* ---- buffer ----------------------------------------------------------------- */
static char *text;
static size_t length, capacity;
static size_t caret, anchor;
static unsigned version = 1;
static char path[200];
static int lang;                       /* 0 plain, 1 C, 2 shell */
enum { L_PLAIN, L_C, L_SH };

static void reserve(size_t n) {
    if (n + 1 <= capacity) return;
    size_t c = capacity ? capacity : 4096;
    while (c < n + 1) c *= 2;
    char *t = realloc(text, c);
    if (!t) return;
    text = t;
    capacity = c;
}

/* ---- lines ------------------------------------------------------------------- */
static size_t *line_start;
static unsigned char *line_state;      /* lexer state at line start (C block comment) */
static size_t line_count, line_cap;
static unsigned lines_version;

static int lex_line(const char *s, size_t n, int state, unsigned char *out);

static void index_lines(void) {
    if (lines_version == version) return;
    lines_version = version;
    line_count = 0;
    size_t i = 0;
    for (;;) {
        if (line_count == line_cap) {
            line_cap = line_cap ? line_cap * 2 : 1024;
            line_start = realloc(line_start, line_cap * sizeof(size_t));
            line_state = realloc(line_state, line_cap);
        }
        line_start[line_count++] = i;
        while (i < length && text[i] != '\n') i++;
        if (i >= length) break;
        i++;
    }
    /* Carry block-comment state from line to line. */
    int st = 0;
    for (size_t l = 0; l < line_count; ++l) {
        line_state[l] = (unsigned char)st;
        if (lang == L_C) {
            size_t a = line_start[l], b = l + 1 < line_count ? line_start[l + 1] - 1 : length;
            /* Fast path: scan for comment delimiters only. */
            int in_str = 0;
            for (size_t k = a; k < b; ++k) {
                char c = text[k];
                if (st) { if (c == '*' && k + 1 < b && text[k + 1] == '/') { st = 0; k++; } continue; }
                if (in_str) { if (c == '\\') k++; else if (c == in_str) in_str = 0; continue; }
                if (c == '"' || c == '\'') in_str = c;
                else if (c == '/' && k + 1 < b && text[k + 1] == '/') break;
                else if (c == '/' && k + 1 < b && text[k + 1] == '*') { st = 1; k++; }
            }
        }
    }
}
static size_t line_end(size_t l) { return l + 1 < line_count ? line_start[l + 1] - 1 : length; }
static size_t line_of(size_t off) {
    size_t lo = 0, hi = line_count;
    while (hi - lo > 1) { size_t mid = (lo + hi) / 2; if (line_start[mid] <= off) lo = mid; else hi = mid; }
    return lo;
}
static int is_cont(size_t i) { return ((unsigned char)text[i] & 0xc0) == 0x80; }
static size_t next_char(size_t i) { if (i < length) i++; while (i < length && is_cont(i)) i++; return i; }
static size_t prev_char(size_t i) { if (i) i--; while (i && is_cont(i)) i--; return i; }
static size_t col_of(size_t off) {
    size_t l = line_of(off), col = 0;
    for (size_t i = line_start[l]; i < off; ++i) {
        if (text[i] == '\t') col = (col / TAB_COLS + 1) * TAB_COLS;
        else if (!is_cont(i)) col++;
    }
    return col;
}
static size_t offset_at(size_t l, float col) {
    size_t i = line_start[l], e = line_end(l), c = 0;
    while (i < e) {
        size_t nc = text[i] == '\t' ? (c / TAB_COLS + 1) * TAB_COLS : c + 1;
        if ((float)nc > col && col - (float)c < ((float)nc - (float)c) * 0.5f) break;
        if ((float)nc > col) { i = next_char(i); break; }
        c = nc;
        i = next_char(i);
    }
    return i;
}

/* ---- undo -------------------------------------------------------------------- */
typedef struct { size_t pos, len; char *data; int insert; unsigned group; } op;
static op *undo_ops, *redo_ops;
static size_t undo_n, undo_cap, redo_n, redo_cap;
static unsigned group_id = 1;
static int typing;                     /* consecutive typed characters share one op */
static long saved_at;                  /* undo_n at last save; -1 unreachable */

static void push_op(op **stack, size_t *n, size_t *cap, op o) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *stack = realloc(*stack, *cap * sizeof(op)); }
    (*stack)[(*n)++] = o;
}
static void clear_redo(void) {
    for (size_t i = 0; i < redo_n; ++i) free(redo_ops[i].data);
    redo_n = 0;
    if (saved_at > (long)undo_n) saved_at = -1;
}
static int modified(void) { return saved_at != (long)undo_n; }
static void end_group(void) { typing = 0; group_id++; }

static void raw_insert(size_t pos, const char *s, size_t n) {
    reserve(length + n);
    memmove(text + pos + n, text + pos, length - pos);
    memcpy(text + pos, s, n);
    length += n;
    text[length] = 0;
    version++;
}
static void raw_delete(size_t a, size_t b) {
    memmove(text + a, text + b, length - b);
    length -= b - a;
    text[length] = 0;
    version++;
}

static void insert_at(size_t pos, const char *s, size_t n, int coalesce) {
    if (!n) return;
    clear_redo();
    op *top = undo_n ? &undo_ops[undo_n - 1] : 0;
    if (coalesce && typing && top && top->insert && top->pos + top->len == pos && top->group == group_id &&
        saved_at != (long)undo_n) {
        top->data = realloc(top->data, top->len + n);
        memcpy(top->data + top->len, s, n);
        top->len += n;
    } else {
        op o = { pos, n, malloc(n), 1, group_id };
        memcpy(o.data, s, n);
        push_op(&undo_ops, &undo_n, &undo_cap, o);
    }
    typing = coalesce;
    raw_insert(pos, s, n);
}
static void delete_at(size_t a, size_t b) {
    if (b <= a) return;
    clear_redo();
    op o = { a, b - a, malloc(b - a), 0, group_id };
    memcpy(o.data, text + a, b - a);
    push_op(&undo_ops, &undo_n, &undo_cap, o);
    typing = 0;
    raw_delete(a, b);
}

static void reset_history(void) {
    for (size_t i = 0; i < undo_n; ++i) free(undo_ops[i].data);
    undo_n = 0;
    clear_redo();
    saved_at = 0;
    typing = 0;
}

static void apply(op *o, int reverse) {
    int ins = o->insert ^ reverse;
    if (ins) { raw_insert(o->pos, o->data, o->len); caret = anchor = o->pos + o->len; }
    else { raw_delete(o->pos, o->pos + o->len); caret = anchor = o->pos; }
}
static void undo(void) {
    if (!undo_n) return;
    typing = 0;
    unsigned g = undo_ops[undo_n - 1].group;
    while (undo_n && undo_ops[undo_n - 1].group == g) {
        op o = undo_ops[--undo_n];
        apply(&o, 1);
        push_op(&redo_ops, &redo_n, &redo_cap, o);
    }
    group_id++;
}
static void redo(void) {
    if (!redo_n) return;
    typing = 0;
    unsigned g = redo_ops[redo_n - 1].group;
    while (redo_n && redo_ops[redo_n - 1].group == g) {
        op o = redo_ops[--redo_n];
        apply(&o, 0);
        push_op(&undo_ops, &undo_n, &undo_cap, o);
    }
    group_id++;
}

/* ---- selection / editing ------------------------------------------------------ */
static size_t sel_a(void) { return caret < anchor ? caret : anchor; }
static size_t sel_b(void) { return caret < anchor ? anchor : caret; }
static int has_sel(void) { return caret != anchor; }
static float want_col = -1;

static void move(size_t to, int extend) { caret = to; if (!extend) anchor = to; typing = 0; }

static void replace_selection(const char *s, size_t n, int coalesce) {
    if (has_sel()) { end_group(); size_t a = sel_a(); delete_at(a, sel_b()); caret = anchor = a; coalesce = 0; }
    insert_at(caret, s, n, coalesce);
    caret = anchor = caret + n;
    if (!coalesce) end_group();
}

/* ---- status message ------------------------------------------------------------- */
static char message[160];
static uint64_t message_until, last_input;
static void say(const char *fmt, const char *arg) {
    snprintf(message, sizeof(message), fmt, arg ? arg : "");
    message_until = emuru_time_us() + 4000000;
    app.dirty = 1;
}

/* ---- files --------------------------------------------------------------------- */
static const char *base_name(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
static int ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}
static void detect_language(void) {
    const char *n = base_name(path);
    if (ends_with(n, ".c") || ends_with(n, ".h") || ends_with(n, ".cpp") || ends_with(n, ".hpp") || ends_with(n, ".cc"))
        lang = L_C;
    else if (ends_with(n, ".sh") || !strcmp(n, ".profile") || !strcmp(n, ".shrc") || ends_with(n, "rc"))
        lang = L_SH;
    else if (length > 2 && text[0] == '#' && text[1] == '!') lang = L_SH;
    else lang = L_PLAIN;
    lines_version = 0;
}

static void update_title(void) {
    static char last[240];
    char t[240];
    snprintf(t, sizeof(t), "%s%s - Edit", path[0] ? base_name(path) : "Untitled", modified() ? " \xe2\x80\xa2" : "");
    if (strcmp(t, last)) { emuru_strlcpy(last, t, sizeof(last)); emuru_window_set_title(app.window, t); }
}

static int load(const char *p) {
    if (emuru_namespace_is_directory(emuru_root_namespace(), p) == 1) return -1;
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), p, EMURU_OPEN_READ, &f) < 0) return -1;
    size_t n_total = 0;
    for (;;) {
        reserve(n_total + 65536);
        long n = emuru_file_read(f, n_total, text + n_total, 65536);
        if (n <= 0) break;
        n_total += (size_t)n;
        if (n < 65536) break;
    }
    emuru_object_close(f.token);
    /* Normalise CRLF to LF on load. */
    size_t w = 0;
    for (size_t r = 0; r < n_total; ++r) if (!(text[r] == '\r' && r + 1 < n_total && text[r + 1] == '\n')) text[w++] = text[r];
    length = w;
    text[length] = 0;
    version++;
    caret = anchor = 0;
    reset_history();
    emuru_strlcpy(path, p, sizeof(path));
    detect_language();
    update_title();
    return 0;
}

static int save_to(const char *p) {
    char dir[200];
    emuru_strlcpy(dir, p, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) { *slash = 0; emuru_namespace_create_directory(emuru_root_namespace(), dir); }
    emuru_file f;
    long r = emuru_namespace_open(emuru_root_namespace(), p, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f);
    if (r < 0) { emuru_log("edit: open %s for writing: %ld", p, r); return -1; }
    long n = length ? emuru_file_write(f, 0, text, length) : 0;
    emuru_object_close(f.token);
    if (n != (long)length) { emuru_log("edit: write %s: %ld of %lu bytes", p, n, (unsigned long)length); return -1; }
    emuru_strlcpy(path, p, sizeof(path));
    end_group();
    saved_at = (long)undo_n;
    detect_language();
    update_title();
    return 0;
}

/* ---- clipboard ------------------------------------------------------------------- */
static void copy_sel(void) {
    if (!has_sel()) return;
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), CLIPBOARD, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) {
        say("Clipboard unavailable", 0);
        return;
    }
    emuru_file_write(f, 0, text + sel_a(), sel_b() - sel_a());
    emuru_object_close(f.token);
}
static void paste(void) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), CLIPBOARD, EMURU_OPEN_READ, &f) < 0) return;
    size_t cap = 65536, n = 0;
    char *buf = malloc(cap);
    for (;;) {
        long r = emuru_file_read(f, n, buf + n, cap - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n < cap) break;
        cap *= 2;
        buf = realloc(buf, cap);
    }
    emuru_object_close(f.token);
    size_t w = 0;
    for (size_t i = 0; i < n; ++i) if (buf[i] != '\r') buf[w++] = buf[i];
    if (w) { end_group(); replace_selection(buf, w, 0); }
    free(buf);
}

/* ---- syntax highlighting ----------------------------------------------------------- */
enum { T_TEXT, T_KEY, T_TYPE, T_STR, T_COM, T_NUM, T_PRE, T_FUNC, T_VAR, T_OP };
static uint32_t palette[10];
static void make_palette(void) {
    palette[T_TEXT] = K.text;
    palette[T_KEY] = K.dark ? kit_mix(K.accent, 0xffffffffu, 0.25f) : K.accent;
    palette[T_TYPE] = K.dark ? kit_mix(K.ok, 0xffffffffu, 0.15f) : kit_mix(K.ok, 0xff000000u, 0.15f);
    palette[T_STR] = K.dark ? kit_mix(K.warn, 0xffffffffu, 0.15f) : kit_mix(K.warn, 0xff000000u, 0.30f);
    palette[T_COM] = kit_mix(K.dim, K.bg, 0.25f);
    palette[T_NUM] = kit_mix(K.danger, K.warn, 0.35f);
    palette[T_PRE] = kit_mix(K.accent, K.danger, 0.55f);
    palette[T_FUNC] = kit_mix(K.text, K.accent, 0.45f);
    palette[T_VAR] = kit_mix(K.ok, K.accent, 0.45f);
    palette[T_OP] = kit_mix(K.text, K.dim, 0.5f);
}

static int ident_c(char c) { return isalnum((unsigned char)c) || c == '_'; }
static int in_list(const char *w, size_t n, const char *const *list) {
    for (int i = 0; list[i]; ++i) if (strlen(list[i]) == n && !memcmp(list[i], w, n)) return 1;
    return 0;
}
static const char *const c_keywords[] = {
    "if", "else", "for", "while", "do", "switch", "case", "default", "break", "continue", "return", "goto",
    "sizeof", "typedef", "struct", "union", "enum", "static", "const", "volatile", "extern", "inline",
    "register", "restrict", "_Static_assert", "_Alignof", "_Noreturn", "__attribute__", "asm", "__asm__", 0 };
static const char *const c_types[] = {
    "void", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "bool", "_Bool",
    "NULL", "true", "false", 0 };
static const char *const sh_keywords[] = {
    "if", "then", "else", "elif", "fi", "for", "in", "do", "done", "while", "until", "case", "esac",
    "function", "return", "local", "export", "break", "continue", "exit", 0 };
static const char *const sh_builtins[] = {
    "echo", "cd", "pwd", "alias", "unalias", "set", "unset", "read", "test", "true", "false", "source",
    "history", "jobs", "fg", "bg", "wait", "kill", "shift", "printf", "type", "exec", "eval", 0 };

static size_t lex_string(const char *s, size_t n, size_t i, char q, unsigned char *out, int vars) {
    out[i++] = T_STR;
    while (i < n) {
        char c = s[i];
        if (c == '\\' && i + 1 < n) { out[i] = out[i + 1] = T_STR; i += 2; continue; }
        if (vars && c == '$') {
            out[i++] = T_VAR;
            if (i < n && s[i] == '{') { while (i < n && s[i] != '}') out[i++] = T_VAR; if (i < n) out[i++] = T_VAR; }
            else while (i < n && (ident_c(s[i]) || strchr("?#@*!$", s[i]))) { out[i++] = T_VAR; if (!ident_c(s[i - 1])) break; }
            continue;
        }
        out[i++] = T_STR;
        if (c == q) break;
    }
    return i;
}

static int lex_c(const char *s, size_t n, int state, unsigned char *out) {
    size_t i = 0;
    if (state) {
        while (i < n) {
            if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') { out[i] = out[i + 1] = T_COM; i += 2; state = 0; break; }
            out[i++] = T_COM;
        }
        if (state) return 1;
    }
    size_t k = i;
    while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
    int pre = i == 0 && k < n && s[k] == '#';
    int include = pre && n - k >= 8 && !memcmp(s + k + 1, "include", 7);
    int directive_done = 0;
    while (i < n) {
        char c = s[i];
        if (c == '/' && i + 1 < n && s[i + 1] == '/') { while (i < n) out[i++] = T_COM; break; }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            out[i] = out[i + 1] = T_COM;
            i += 2;
            state = 1;
            while (i < n) {
                if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') { out[i] = out[i + 1] = T_COM; i += 2; state = 0; break; }
                out[i++] = T_COM;
            }
            continue;
        }
        if (c == '"' || c == '\'') { i = lex_string(s, n, i, c, out, 0); continue; }
        if (include && c == '<') { while (i < n && s[i] != '>') out[i++] = T_STR; if (i < n) out[i++] = T_STR; continue; }
        if ((isdigit((unsigned char)c) || (c == '.' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) &&
            (i == 0 || !ident_c(s[i - 1]))) {
            while (i < n && (ident_c(s[i]) || s[i] == '.')) out[i++] = T_NUM;
            continue;
        }
        if (ident_c(c)) {
            size_t a = i;
            while (i < n && ident_c(s[i])) i++;
            size_t len = i - a;
            int t = T_TEXT;
            if (pre && !directive_done) { t = T_PRE; directive_done = 1; }
            else if (in_list(s + a, len, c_keywords)) t = T_KEY;
            else if (in_list(s + a, len, c_types) || (len > 2 && s[i - 2] == '_' && s[i - 1] == 't')) t = T_TYPE;
            else {
                size_t j = i;
                while (j < n && s[j] == ' ') j++;
                if (j < n && s[j] == '(') t = T_FUNC;
                else if (len > 1) {
                    int upper = 1;
                    for (size_t q = a; q < i; ++q) if (islower((unsigned char)s[q])) upper = 0;
                    if (upper && !isdigit((unsigned char)s[a])) t = T_NUM;   /* MACRO_CONSTANTS */
                }
            }
            memset(out + a, t, len);
            continue;
        }
        out[i++] = pre ? T_PRE : (strchr("{}()[];,", c) ? T_OP : T_TEXT);
    }
    return state;
}

static void lex_sh(const char *s, size_t n, unsigned char *out) {
    size_t i = 0;
    int command_pos = 1;
    while (i < n) {
        char c = s[i];
        if (c == '#' && (i == 0 || isspace((unsigned char)s[i - 1]))) { while (i < n) out[i++] = T_COM; break; }
        if (c == '\'') { i = lex_string(s, n, i, '\'', out, 0); command_pos = 0; continue; }
        if (c == '"') { i = lex_string(s, n, i, '"', out, 1); command_pos = 0; continue; }
        if (c == '$') {
            out[i++] = T_VAR;
            if (i < n && (s[i] == '{' || s[i] == '(')) { char close = s[i] == '{' ? '}' : ')'; if (close == '}') { while (i < n && s[i] != '}') out[i++] = T_VAR; if (i < n) out[i++] = T_VAR; } else { out[i++] = T_VAR; command_pos = 1; } }
            else if (i < n && !ident_c(s[i])) out[i++] = T_VAR;
            else while (i < n && ident_c(s[i])) out[i++] = T_VAR;
            continue;
        }
        if (strchr("|&;<>()", c)) { out[i++] = T_KEY; if (c != '<' && c != '>') command_pos = 1; continue; }
        if (isspace((unsigned char)c)) { out[i++] = T_TEXT; continue; }
        size_t a = i;
        while (i < n && !isspace((unsigned char)s[i]) && !strchr("|&;<>()\"'$", s[i])) i++;
        size_t len = i - a;
        int t = T_TEXT;
        const char *eq = memchr(s + a, '=', len);
        if (command_pos && eq && eq > s + a) {
            memset(out + a, T_VAR, (size_t)(eq - (s + a)));
            memset(out + (eq - s), T_OP, 1);
            memset(out + (eq - s) + 1, T_TEXT, (size_t)(i - (size_t)(eq - s) - 1));
            continue;
        }
        if (in_list(s + a, len, sh_keywords)) { t = T_KEY; command_pos = 1; }
        else if (command_pos && in_list(s + a, len, sh_builtins)) { t = T_FUNC; command_pos = 0; }
        else if (command_pos) { t = T_FUNC; command_pos = 0; }
        else if (isdigit((unsigned char)s[a])) t = T_NUM;
        else if (s[a] == '-') t = T_TYPE;
        memset(out + a, t, len);
    }
}

static int lex_line(const char *s, size_t n, int state, unsigned char *out) {
    if (lang == L_C) return lex_c(s, n, state, out);
    if (lang == L_SH) lex_sh(s, n, out); else memset(out, T_TEXT, n);
    return 0;
}

/* ---- search ------------------------------------------------------------------------ */
static int find_open, find_focus, goto_mode;
static char query[128], last_query[128];
static size_t find_origin;
static int match_case;

static int match_at(size_t i, const char *q, size_t qn) {
    if (i + qn > length) return 0;
    if (match_case) return !memcmp(text + i, q, qn);
    for (size_t k = 0; k < qn; ++k)
        if (tolower((unsigned char)text[i + k]) != tolower((unsigned char)q[k])) return 0;
    return 1;
}
static void count_matches(int *total, int *current) {
    size_t qn = strlen(query);
    *total = *current = 0;
    if (!qn) return;
    for (size_t i = 0; i + qn <= length; ++i)
        if (match_at(i, query, qn)) { (*total)++; if (i == sel_a() && sel_b() - sel_a() == qn) *current = *total; i += qn - 1; }
}
static int find_from(size_t start, int backwards) {
    size_t qn = strlen(query);
    if (!qn || qn > length) return 0;
    if (!backwards) {
        for (size_t pass = 0; pass < 2; ++pass)
            for (size_t i = pass ? 0 : start; i + qn <= length && (!pass || i < start); ++i)
                if (match_at(i, query, qn)) { anchor = i; caret = i + qn; return 1; }
    } else {
        for (size_t pass = 0; pass < 2; ++pass) {
            size_t i = pass ? length - qn + 1 : (start > 0 ? start : 0);
            while (i-- > 0) {
                if (pass && i < start) break;
                if (match_at(i, query, qn)) { anchor = i; caret = i + qn; return 1; }
            }
        }
    }
    return 0;
}
static void find_next(int backwards) {
    if (!query[0]) return;
    size_t start = backwards ? sel_a() : (has_sel() ? sel_a() + 1 : caret);
    if (!find_from(start, backwards)) say("No matches for \"%s\"", query);
}
static void goto_line(void) {
    long n = atol(query);
    index_lines();
    if (n < 1) n = 1;
    if ((size_t)n > line_count) n = (long)line_count;
    move(line_start[n - 1], 0);
}

/* ---- dialogs ------------------------------------------------------------------------- */
static int dialog;                     /* 0 none, 1 open, 2 save as, 3 unsaved changes */
static int pending;                    /* after the unsaved prompt: 1 close, 2 new, 3 open */
static char dialog_path[200], dialog_error[96], listed_dir[200];
static emuru_entry entries[64];
static int entry_count;
static float dialog_scroll;

static void open_dialog(int mode) {
    dialog = mode;
    dialog_error[0] = 0;
    if (path[0]) {
        emuru_strlcpy(dialog_path, path, sizeof(dialog_path));
        if (mode == 1) { char *s = strrchr(dialog_path, '/'); if (s) s[1] = 0; }
    } else snprintf(dialog_path, sizeof(dialog_path), DOCS "/%s", mode == 2 ? "untitled.c" : "");
    listed_dir[0] = 0;
    app.keyboard_focus = 0;
}
static void do_new(void) {
    length = 0; text[0] = 0; version++; caret = anchor = 0;
    path[0] = 0; lang = L_PLAIN; reset_history(); update_title();
}
static void after_prompt(void) {
    int p = pending;
    pending = 0;
    if (p == 1) app.running = 0;
    else if (p == 2) do_new();
    else if (p == 3) open_dialog(1);
}
static void guarded(int what) {
    if (modified()) { pending = what; dialog = 3; return; }
    pending = what;
    after_prompt();
}
static void dialog_confirm(void) {
    if (dialog == 1) {
        if (emuru_namespace_is_directory(emuru_root_namespace(), dialog_path) == 1) {
            size_t n = strlen(dialog_path);
            if (n && dialog_path[n - 1] != '/' && n + 1 < sizeof(dialog_path)) strcat(dialog_path, "/");
            return;
        }
        if (load(dialog_path)) { snprintf(dialog_error, sizeof(dialog_error), "Cannot open that file"); return; }
        dialog = 0;
        say("Opened %s", path);
    } else if (dialog == 2) {
        size_t n = strlen(dialog_path);
        if (!n || dialog_path[n - 1] == '/') { snprintf(dialog_error, sizeof(dialog_error), "Enter a file name"); return; }
        if (save_to(dialog_path)) { snprintf(dialog_error, sizeof(dialog_error), "Cannot write there"); return; }
        dialog = 0;
        say("Saved %s", path);
        after_prompt();
    }
}
static void save(void) {
    if (!path[0]) { open_dialog(2); return; }
    if (save_to(path)) say("Could not save %s", path); else say("Saved %s", path);
}

/* ---- keyboard -------------------------------------------------------------------------- */
static int font_index = 2;
static const int font_sizes[] = { 11, 12, 14, 16, 18, 20, 24 };
static float line_h = 20, cw = 8;
static float view_rows = 20;

static size_t word_left(size_t i) {
    while (i && isspace((unsigned char)text[i - 1])) i--;
    if (i && ident_c(text[i - 1])) while (i && ident_c(text[i - 1])) i--;
    else if (i) i--;
    return i;
}
static size_t word_right(size_t i) {
    while (i < length && isspace((unsigned char)text[i])) i++;
    if (i < length && ident_c(text[i])) while (i < length && ident_c(text[i])) i++;
    else if (i < length) i++;
    return i;
}

static void indent_lines(int out) {
    index_lines();
    size_t l0 = line_of(sel_a()), l1 = line_of(sel_b() > sel_a() && sel_b() == line_start[line_of(sel_b())] ? sel_b() - 1 : sel_b());
    end_group();
    long delta_first = 0, delta_total = 0;
    for (size_t l = l1 + 1; l-- > l0;) {
        index_lines();
        size_t s = line_start[l];
        if (!out) { insert_at(s, "    ", 4, 0); if (l == l0) delta_first = 4; delta_total += 4; }
        else {
            size_t k = 0;
            while (k < 4 && s + k < length && text[s + k] == ' ') k++;
            if (!k && s < length && text[s] == '\t') k = 1;
            if (k) { delete_at(s, s + k); if (l == l0) delta_first = -(long)k; delta_total -= (long)k; }
        }
    }
    end_group();
    size_t a = sel_a(), b = sel_b();
    int caret_first = caret < anchor;
    a = (size_t)((long)a + delta_first < (long)line_start[l0] ? (long)line_start[l0] : (long)a + delta_first);
    b = (size_t)((long)b + delta_total);
    if (caret_first) { caret = a; anchor = b; } else { anchor = a; caret = b; }
}

static void toggle_comment(void) {
    const char *mark = lang == L_SH ? "# " : "// ";
    size_t mn = strlen(mark);
    index_lines();
    size_t l0 = line_of(sel_a()), l1 = line_of(sel_b());
    int all = 1;
    for (size_t l = l0; l <= l1; ++l) {
        size_t s = line_start[l], e = line_end(l);
        while (s < e && (text[s] == ' ' || text[s] == '\t')) s++;
        if (s < e && strncmp(text + s, mark, mn - 1)) all = 0;
    }
    end_group();
    for (size_t l = l1 + 1; l-- > l0;) {
        index_lines();
        size_t s = line_start[l], e = line_end(l);
        while (s < e && (text[s] == ' ' || text[s] == '\t')) s++;
        if (s == e) continue;
        if (all) delete_at(s, s + (s + mn <= e && !strncmp(text + s, mark, mn) ? mn : mn - 1));
        else insert_at(s, mark, mn, 0);
    }
    end_group();
    index_lines();
    anchor = line_start[l0];
    caret = line_end(line_of(l1 < line_count ? line_start[l1] : length));
}

static void on_key(const emuru_event *e) {
    if (e->value == 0) return;
    last_input = emuru_time_us();
    int ctrl = (e->modifiers & EMURU_MOD_CTRL) != 0, shift = (e->modifiers & EMURU_MOD_SHIFT) != 0;
    int alt = (e->modifiers & (EMURU_MOD_ALT | EMURU_MOD_META)) != 0;
    index_lines();
    if (dialog == 3) {
        if (e->code == EMURU_KEY_ESC) { dialog = 0; pending = 0; }
        else if (e->code == EMURU_KEY_ENTER) { dialog = 0; if (path[0]) { save_to(path); after_prompt(); } else open_dialog(2); }
        return;
    }
    if (dialog) {
        if (e->code == EMURU_KEY_ESC) { dialog = 0; pending = 0; }
        else if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) dialog_confirm();
        return;                        /* characters go to the path field */
    }
    if (find_open && find_focus) {
        if (e->code == EMURU_KEY_ESC) { find_open = 0; find_focus = 0; return; }
        if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) {
            if (goto_mode) { goto_line(); find_open = 0; find_focus = 0; } else find_next(shift);
            return;
        }
        if (!ctrl && e->code != KEY_F3) return;   /* characters go to the find field */
    }
    if (e->code == KEY_F3) { find_next(shift); return; }
    if (ctrl) {
        switch (e->code) {
        case 31: if (shift) open_dialog(2); else save(); return;               /* S */
        case 24: guarded(3); return;                                            /* O */
        case 49: guarded(2); return;                                            /* N */
        case 33: case 34:                                                        /* F, G */
            find_open = find_focus = 1;
            goto_mode = e->code == 34;
            if (goto_mode) query[0] = 0;
            else if (has_sel() && sel_b() - sel_a() < sizeof(query) && !memchr(text + sel_a(), '\n', sel_b() - sel_a())) {
                memcpy(query, text + sel_a(), sel_b() - sel_a());
                query[sel_b() - sel_a()] = 0;
            }
            find_origin = sel_a();
            app.keyboard_focus = 0;
            return;
        case 30: anchor = 0; caret = length; return;                            /* A */
        case 46: copy_sel(); return;                                            /* C */
        case 45: if (has_sel()) { copy_sel(); end_group(); delete_at(sel_a(), sel_b()); caret = anchor = sel_a(); end_group(); } return;
        case 47: paste(); return;                                               /* V */
        case 44: if (shift) redo(); else undo(); return;                        /* Z */
        case 21: redo(); return;                                                /* Y */
        case 32: {                                                              /* D: duplicate line */
            size_t l = line_of(caret), s = line_start[l], en = line_end(l);
            size_t n = en - s;
            char *dup = malloc(n + 1);
            dup[0] = '\n';
            memcpy(dup + 1, text + s, n);
            end_group();
            insert_at(en, dup, n + 1, 0);
            end_group();
            free(dup);
            caret = anchor = caret + n + 1;
            return;
        }
        case 53: toggle_comment(); return;                                      /* / */
        case 13: if (font_index < 6) font_index++; return;                      /* = */
        case 12: if (font_index > 0) font_index--; return;                      /* - */
        case 11: font_index = 2; return;                                        /* 0 */
        case EMURU_KEY_HOME: move(0, shift); return;
        case EMURU_KEY_END: move(length, shift); return;
        case EMURU_KEY_LEFT: move(word_left(caret), shift); want_col = -1; return;
        case EMURU_KEY_RIGHT: move(word_right(caret), shift); want_col = -1; return;
        }
        return;
    }
    size_t l = line_of(caret);
    switch (e->code) {
    case EMURU_KEY_LEFT:
        if (has_sel() && !shift) move(sel_a(), 0); else move(prev_char(caret), shift);
        want_col = -1; return;
    case EMURU_KEY_RIGHT:
        if (has_sel() && !shift) move(sel_b(), 0); else move(next_char(caret), shift);
        want_col = -1; return;
    case EMURU_KEY_UP: case EMURU_KEY_DOWN: case EMURU_KEY_PAGEUP: case EMURU_KEY_PAGEDOWN: {
        if (want_col < 0) want_col = (float)col_of(caret);
        long step = e->code == EMURU_KEY_UP ? -1 : e->code == EMURU_KEY_DOWN ? 1
                  : e->code == EMURU_KEY_PAGEUP ? -(long)view_rows + 1 : (long)view_rows - 1;
        long t = (long)l + step;
        if (t < 0) { move(0, shift); return; }
        if (t >= (long)line_count) { move(length, shift); return; }
        move(offset_at((size_t)t, want_col), shift);
        return;
    }
    case EMURU_KEY_HOME: {
        size_t s = line_start[l], k = s;
        while (k < length && (text[k] == ' ' || text[k] == '\t')) k++;
        move(caret == k ? s : k, shift);                                         /* smart home */
        want_col = -1; return;
    }
    case EMURU_KEY_END: move(line_end(l), shift); want_col = -1; return;
    case EMURU_KEY_BACKSPACE:
        if (has_sel()) { end_group(); size_t a = sel_a(); delete_at(a, sel_b()); caret = anchor = a; end_group(); }
        else if (caret) {
            size_t a = prev_char(caret);
            /* Backspace over soft-tab indentation removes up to four spaces. */
            size_t s = line_start[l];
            int all_space = 1;
            for (size_t k = s; k < caret; ++k) if (text[k] != ' ') all_space = 0;
            if (all_space && caret > s) { size_t col = caret - s; size_t drop = col % 4 ? col % 4 : 4; a = caret - drop; }
            end_group(); delete_at(a, caret); caret = anchor = a;
        }
        break;
    case EMURU_KEY_DELETE:
        if (has_sel()) { end_group(); size_t a = sel_a(); delete_at(a, sel_b()); caret = anchor = a; end_group(); }
        else if (caret < length) { end_group(); delete_at(caret, next_char(caret)); }
        break;
    case EMURU_KEY_ENTER: case EMURU_KEY_KPENTER: {
        /* Auto-indent: copy the current line's leading whitespace; one more
         * level after an opening brace. */
        char buf[160];
        size_t n = 0, s = line_start[l];
        buf[n++] = '\n';
        for (size_t k = s; k < caret && n < 120 && (text[k] == ' ' || text[k] == '\t'); ++k) buf[n++] = text[k];
        size_t p = caret;
        while (p > s && text[p - 1] == ' ') p--;
        if (p > s && (text[p - 1] == '{' || (lang == L_SH && p >= s + 4 && (!strncmp(text + p - 4, "then", 4) || !strncmp(text + p - 2, "do", 2)))))
            { memcpy(buf + n, "    ", 4); n += 4; }
        end_group();
        replace_selection(buf, n, 0);
        break;
    }
    case EMURU_KEY_TAB:
        if (has_sel() && line_of(sel_a()) != line_of(sel_b())) { indent_lines(shift); return; }
        if (shift) { indent_lines(1); return; }
        { size_t col = col_of(caret), n = TAB_COLS - col % TAB_COLS; replace_selection("    ", n, 0); }
        break;
    case EMURU_KEY_ESC: anchor = caret; return;
    default:
        if (!alt && e->text >= 32 && e->text < 127) {
            char c = (char)e->text;
            /* Typing a closing brace on a blank line dedents it. */
            if (c == '}' && !has_sel()) {
                size_t s = line_start[l];
                int blank = caret - s >= 4;
                for (size_t k = s; k < caret; ++k) if (text[k] != ' ') blank = 0;
                if (blank) { end_group(); delete_at(caret - 4, caret); caret = anchor = caret - 4; }
            }
            replace_selection(&c, 1, 1);
        } else if (!alt && e->text >= 0x80) {
            char u[4];
            size_t n = 0;
            uint32_t cp = e->text;
            if (cp < 0x800) { u[n++] = (char)(0xc0 | (cp >> 6)); u[n++] = (char)(0x80 | (cp & 63)); }
            else { u[n++] = (char)(0xe0 | (cp >> 12)); u[n++] = (char)(0x80 | ((cp >> 6) & 63)); u[n++] = (char)(0x80 | (cp & 63)); }
            replace_selection(u, n, 1);
        } else return;
    }
    want_col = -1;
}

static float scroll_y, scroll_x;

static void event(ui_app *a, const emuru_event *e) {
    if (e->kind == EMURU_EVENT_KEY) on_key(e);
    else if (e->kind == EMURU_EVENT_WHEEL) {
        if (dialog) return;
        if (a->modifiers & EMURU_MOD_CTRL) {
            if (e->value > 0 && font_index < 6) font_index++;
            else if (e->value < 0 && font_index > 0) font_index--;
        } else if (a->modifiers & EMURU_MOD_SHIFT) scroll_x -= e->value * cw * 6;
        else scroll_y -= e->value * line_h * 3;
    } else if (e->kind == EMURU_EVENT_CLOSE) {
        if (modified() && pending != 1) { a->running = 1; pending = 1; dialog = 3; }
    }
    update_title();
}

/* ---- drawing ----------------------------------------------------------------------------- */
static unsigned char *colors;
static size_t colors_cap;

static void draw_top(ui_app *a, ui_gfx *g, float w) {
    ui_fill(g, 0, 0, w, TOP_H, K.panel);
    ui_fill(g, 0, TOP_H - 1, w, 1, K.border);
    float x = 8;
    if (kit_icon_button(a, g, 10, (ui_rect){ x, 4, 32, 32 }, ICON_FOLDER_OPEN, 1, 0)) guarded(3);
    x += 34;
    if (kit_icon_button(a, g, 11, (ui_rect){ x, 4, 32, 32 }, ICON_SAVE, 1, 0)) save();
    x += 34;
    if (kit_icon_button(a, g, 12, (ui_rect){ x, 4, 32, 32 }, ICON_SEARCH, 1, find_open && !goto_mode)) {
        if (find_open && !goto_mode) find_open = find_focus = 0; else { find_open = find_focus = 1; goto_mode = 0; }
    }
    x += 40;
    ui_fill(g, x - 4, 10, 1, TOP_H - 20, K.border);
    x += 8;
    const char *name = path[0] ? base_name(path) : "Untitled";
    float nw = ui_text_width(K.bold, name);
    ui_text_box(g, K.bold, (ui_rect){ x, 0, nw + 2, TOP_H }, 0, K.text, name);
    x += nw + 8;
    if (modified()) { ui_circle(g, x + 4, TOP_H / 2, 4, K.accent); x += 16; }
    const char *lang_name = lang == L_C ? "C" : lang == L_SH ? "Shell" : "Plain text";
    float lw = ui_text_width(K.small, lang_name) + 20;
    ui_rect pill = { w - lw - 12, 10, lw, 20 };
    ui_round(g, pill.x, pill.y, pill.w, pill.h, 10, K.sel);
    ui_text_box(g, K.small, pill, 1, K.text, lang_name);
    if (path[0]) {
        char dir[200];
        emuru_strlcpy(dir, path, sizeof(dir));
        char *s = strrchr(dir, '/');
        if (s) *s = 0;
        kit_label(g, K.small, (ui_rect){ x, 0, pill.x - x - 12, TOP_H }, 0, K.dim, dir[0] ? dir : "/");
    }
}

static void draw_find(ui_app *a, ui_gfx *g, float w, float y) {
    ui_fill(g, 0, y, w, FIND_H, K.surface);
    ui_fill(g, 0, y + FIND_H - 1, w, 1, K.border);
    float x = 12;
    ui_icon(g, K.icons, goto_mode ? ICON_FORWARD : ICON_SEARCH, (ui_rect){ x, y, 20, FIND_H }, K.dim);
    x += 28;
    float fw = kit_minf(320, w - 260);
    ui_rect field = { x, y + 5, fw, FIND_H - 10 };
    if (ui_inside(a, field) && a->mouse_pressed) find_focus = 1;
    kit_field(a, g, 20, field, query, sizeof(query), goto_mode ? "Line number" : "Find", find_focus && !dialog);
    if (!find_focus && a->keyboard_focus == 20) a->keyboard_focus = 0;
    if (!goto_mode && strcmp(query, last_query)) {
        emuru_strlcpy(last_query, query, sizeof(last_query));
        if (query[0]) { if (!find_from(find_origin, 0)) anchor = caret; }
    }
    x += fw + 12;
    if (goto_mode) {
        char hint[64];
        snprintf(hint, sizeof(hint), "of %lu  \xc2\xb7  Enter to jump", (unsigned long)line_count);
        ui_text_box(g, K.small, (ui_rect){ x, y, 200, FIND_H }, 0, K.dim, hint);
    } else {
        int total, current;
        count_matches(&total, &current);
        char info[48];
        if (!query[0]) info[0] = 0;
        else if (!total) snprintf(info, sizeof(info), "No results");
        else if (current) snprintf(info, sizeof(info), "%d of %d", current, total);
        else snprintf(info, sizeof(info), "%d matches", total);
        ui_text_box(g, K.small, (ui_rect){ x, y, 90, FIND_H }, 0, total || !query[0] ? K.dim : K.danger, info);
        x += 92;
        if (kit_icon_button(a, g, 21, (ui_rect){ x, y + 4, 32, 32 }, ICON_CHEVRON_UP, query[0] != 0, 0)) find_next(1);
        x += 34;
        if (kit_icon_button(a, g, 22, (ui_rect){ x, y + 4, 32, 32 }, ICON_EXPAND, query[0] != 0, 0)) find_next(0);
        x += 38;
        if (x + 50 < w - 44 && kit_button_ex(a, g, 23, (ui_rect){ x, y + 6, 40, FIND_H - 12 }, "Aa", 0, KIT_FLAT, 1, match_case))
            match_case = !match_case;
    }
    if (kit_icon_button(a, g, 24, (ui_rect){ w - 40, y + 4, 32, 32 }, ICON_CLOSE, 1, 0)) find_open = find_focus = 0;
}

static void draw_dialog(ui_app *a, ui_gfx *g) {
    if (dialog == 3) {
        ui_rect r = kit_modal(a, g, 440, 168);
        ui_text(g, K.bold, r.x + KIT_PAD, r.y + KIT_PAD, K.text, "Save changes?");
        char msg[200];
        snprintf(msg, sizeof(msg), "%s has unsaved changes.", path[0] ? base_name(path) : "This document");
        kit_label(g, K.body, (ui_rect){ r.x + KIT_PAD, r.y + 48, r.w - 2 * KIT_PAD, 24 }, 0, K.dim, msg);
        float bw = 96, by = r.y + r.h - KIT_PAD - KIT_ROW, bx = r.x + r.w - KIT_PAD - bw;
        if (kit_button(a, g, 40, (ui_rect){ bx, by, bw, KIT_ROW }, "Save", KIT_PRIMARY)) {
            dialog = 0;
            if (path[0]) { save_to(path); after_prompt(); } else open_dialog(2);
        }
        bx -= bw + KIT_GAP;
        if (kit_button(a, g, 41, (ui_rect){ bx, by, bw, KIT_ROW }, "Don't save", KIT_BUTTON)) { dialog = 0; saved_at = (long)undo_n; after_prompt(); }
        bx -= bw + KIT_GAP;
        if (kit_button(a, g, 42, (ui_rect){ bx, by, bw, KIT_ROW }, "Cancel", KIT_BUTTON)) { dialog = 0; pending = 0; }
        return;
    }
    ui_rect r = kit_modal(a, g, 560, 420);
    ui_text(g, K.bold, r.x + KIT_PAD, r.y + KIT_PAD, K.text, dialog == 1 ? "Open file" : "Save as");
    ui_rect field = { r.x + KIT_PAD, r.y + 44, r.w - 2 * KIT_PAD, KIT_ROW };
    kit_field(a, g, 30, field, dialog_path, sizeof(dialog_path), "/home/system/Documents/file.c", 1);
    /* Directory listing of the path typed so far. */
    char dir[200];
    emuru_strlcpy(dir, dialog_path, sizeof(dir));
    char *s = strrchr(dir, '/');
    if (s) s[s == dir ? 1 : 0] = 0; else strcpy(dir, "/");
    if (strcmp(dir, listed_dir)) {
        emuru_strlcpy(listed_dir, dir, sizeof(listed_dir));
        long n = emuru_namespace_list(emuru_root_namespace(), dir, entries, 64);
        entry_count = n < 0 ? 0 : (int)n;
        dialog_scroll = 0;
    }
    ui_rect list = { r.x + KIT_PAD, r.y + 84, r.w - 2 * KIT_PAD, r.h - 84 - KIT_PAD - KIT_ROW - 28 };
    ui_fill(g, list.x, list.y, list.w, list.h, K.bg);
    ui_border(g, list.x, list.y, list.w, list.h, 1, K.border);
    if (a->wheel && ui_inside(a, list)) dialog_scroll -= a->wheel * 56;
    float content = (entry_count + 1) * 28.0f;
    dialog_scroll = kit_clampf(dialog_scroll, 0, kit_maxf(0, content - list.h));
    ui_clip_push(g, list.x, list.y, list.w, list.h);
    for (int i = -1; i < entry_count; ++i) {
        ui_rect row = { list.x, list.y + (i + 1) * 28.0f - dialog_scroll, list.w, 28 };
        if (row.y + 28 < list.y || row.y > list.y + list.h) continue;
        const char *name = i < 0 ? ".." : entries[i].name;
        int is_dir = i < 0 || entries[i].kind == EMURU_ENTRY_DIRECTORY;
        if (i < 0 && !strcmp(dir, "/")) continue;
        int over = ui_inside(a, row) && ui_inside(a, list);
        if (over) ui_fill(g, row.x, row.y, row.w, row.h, K.hover);
        ui_icon(g, K.icons, is_dir ? ICON_FOLDER : ICON_DOCUMENT, (ui_rect){ row.x + 8, row.y, 20, 28 }, is_dir ? K.warn : K.dim);
        kit_label(g, K.body, (ui_rect){ row.x + 36, row.y, row.w - 120, 28 }, 0, K.text, name);
        if (!is_dir) {
            char sz[24];
            kit_human_size(entries[i].size, sz, sizeof(sz));
            ui_text_box(g, K.small, (ui_rect){ row.x, row.y, row.w - 10, 28 }, 2, K.dim, sz);
        }
        if (over && a->mouse_pressed) {
            char next[200];
            if (i < 0) {
                emuru_strlcpy(next, dir, sizeof(next));
                char *p = strrchr(next, '/');
                if (p && p != next) p[1] = 0, *p = 0;
                if (p == next) strcpy(next, "/");
                size_t n = strlen(next);
                if (n > 1) strcat(next, "/");
            } else snprintf(next, sizeof(next), "%s%s%s%s", dir, strcmp(dir, "/") ? "/" : "", name, is_dir ? "/" : "");
            emuru_strlcpy(dialog_path, next, sizeof(dialog_path));
            if (!is_dir && a->double_click) dialog_confirm();
        }
    }
    ui_clip_pop(g);
    if (dialog_error[0]) ui_text(g, K.small, r.x + KIT_PAD, r.y + r.h - KIT_PAD - KIT_ROW - 20, K.danger, dialog_error);
    float bw = 96, by = r.y + r.h - KIT_PAD - KIT_ROW, bx = r.x + r.w - KIT_PAD - bw;
    if (kit_button(a, g, 31, (ui_rect){ bx, by, bw, KIT_ROW }, dialog == 1 ? "Open" : "Save", KIT_PRIMARY)) dialog_confirm();
    bx -= bw + KIT_GAP;
    if (kit_button(a, g, 32, (ui_rect){ bx, by, bw, KIT_ROW }, "Cancel", KIT_BUTTON)) { dialog = 0; pending = 0; }
}

static void draw(ui_app *a, ui_gfx *g) {
    uint64_t now = emuru_time_us();
    float w = (float)a->width, h = (float)a->height;
    ui_font *mono = ui_font_get("mono", font_sizes[font_index]);
    ui_font *mono_bold = ui_font_get("mono-bold", font_sizes[font_index]);
    if (!mono_bold) mono_bold = mono;
    const ui_glyph *m = ui_font_glyph(mono, 'M');
    cw = m ? m->advance : 8;
    line_h = (float)mono->line_height + 4;
    index_lines();
    kit_input saved = { 0 };
    int modal = dialog != 0;
    if (modal) saved = kit_input_block(a);

    float top = TOP_H + (find_open ? FIND_H : 0), bottom = h - STATUS_H, view_h = bottom - top;
    view_rows = view_h / line_h;
    char digits[24];
    snprintf(digits, sizeof(digits), "%lu", (unsigned long)line_count);
    size_t nd = strlen(digits) < 3 ? 3 : strlen(digits);
    float gutter = nd * cw + 28;
    float text_x = gutter + 10, view_w = w - SCROLL_W;
    float content = line_count * line_h + view_h * 0.5f;

    /* Mouse in the text area */
    static int dragging;
    int in_text = a->mouse_y >= top && a->mouse_y < bottom && a->mouse_x < view_w;
    if (a->mouse_pressed && in_text) { dragging = 1; find_focus = 0; a->keyboard_focus = 0; }
    if (dragging && (a->mouse_pressed || a->mouse_down)) {
        float my = kit_clampf((float)a->mouse_y, top, bottom - 1);
        size_t l = (size_t)kit_maxf(0, (my - top + scroll_y) / line_h);
        if (l >= line_count) l = line_count - 1;
        float col = ((float)a->mouse_x - text_x + scroll_x) / cw;
        size_t at = a->mouse_x < gutter ? line_start[l] : offset_at(l, kit_maxf(0, col));
        if (a->mouse_pressed) {
            if (a->double_click) {
                size_t s = at, e2 = at;
                while (s > 0 && ident_c(text[s - 1])) s--;
                while (e2 < length && ident_c(text[e2])) e2++;
                anchor = s; caret = e2;
            } else if (a->mouse_x < gutter) { anchor = line_start[l]; caret = l + 1 < line_count ? line_start[l + 1] : length; }
            else move(at, (a->modifiers & EMURU_MOD_SHIFT) != 0);
            end_group();
            last_input = now;
        } else {
            caret = a->mouse_x < gutter ? (l + 1 < line_count && line_start[l] >= anchor ? line_start[l + 1] : line_start[l]) : at;
            if (a->mouse_y < top) scroll_y -= line_h; else if (a->mouse_y >= bottom) scroll_y += line_h;
        }
        want_col = -1;
    }
    if (!a->mouse_down) dragging = 0;
    a->animating = dragging;

    /* Keep the caret in view when it moves. */
    static size_t last_caret = (size_t)-1;
    static unsigned last_version;
    size_t cl = line_of(caret);
    float caret_y = cl * line_h, caret_x = col_of(caret) * cw;
    if (caret != last_caret || version != last_version) {
        if (caret_y < scroll_y) scroll_y = caret_y;
        if (caret_y + line_h > scroll_y + view_h) scroll_y = caret_y + line_h - view_h;
        float tw = view_w - text_x - 8;
        if (caret_x < scroll_x) scroll_x = kit_maxf(0, caret_x - cw * 8);
        if (caret_x + cw > scroll_x + tw) scroll_x = caret_x + cw * 8 - tw;
        last_caret = caret;
        last_version = version;
    }
    scroll_y = kit_clampf(scroll_y, 0, kit_maxf(0, content - view_h));
    if (scroll_x < 0) scroll_x = 0;

    ui_fill(g, 0, 0, w, h, K.bg);
    uint32_t gutter_bg = kit_mix(K.bg, K.surface, 0.6f);
    ui_fill(g, 0, top, gutter, view_h, gutter_bg);
    ui_fill(g, gutter - 1, top, 1, view_h, K.border);

    size_t first = (size_t)(scroll_y / line_h);
    size_t s0 = sel_a(), s1 = sel_b();
    size_t qn = (find_open && !goto_mode) ? strlen(query) : 0;
    ui_font *num_font = ui_font_get("mono", font_sizes[font_index] > 12 ? font_sizes[font_index] - 2 : font_sizes[font_index]);
    for (size_t l = first; l < line_count; ++l) {
        float y = top + l * line_h - scroll_y;
        if (y > bottom) break;
        size_t a0 = line_start[l], a1 = line_end(l), n = a1 - a0;
        int current = l == cl;
        /* Gutter */
        char num[24];
        snprintf(num, sizeof(num), "%lu", (unsigned long)(l + 1));
        ui_text_box(g, num_font, (ui_rect){ 0, y, gutter - 14, line_h }, 2, current ? K.text : K.faint, num);
        ui_clip_push(g, gutter, top, view_w - gutter, view_h);
        if (current && !has_sel()) ui_fill(g, gutter, y, view_w - gutter, line_h, kit_mix(K.bg, K.surface, K.dark ? 0.7f : 0.9f));
        float x0 = text_x - scroll_x;
        /* Selection */
        if (s1 > s0 && s0 <= a1 && s1 > a0) {
            size_t from = s0 > a0 ? s0 : a0, to = s1 < a1 ? s1 : a1;
            float xa = x0 + col_of(from) * cw, xb = x0 + col_of(to) * cw;
            if (s1 > a1) xb += cw * 0.6f;
            ui_fill(g, xa, y, kit_maxf(xb - xa, 2), line_h, a->focused ? K.sel : K.border);
        }
        /* Search hits */
        if (qn && n >= qn) {
            for (size_t i = a0; i + qn <= a1; ++i) {
                if (!match_at(i, query, qn)) continue;
                float xa = x0 + col_of(i) * cw, xb = x0 + col_of(i + qn) * cw;
                int cur = i == s0 && s1 - s0 == qn;
                ui_round(g, xa - 1, y + 1, xb - xa + 2, line_h - 2, 3, UI_ALPHA(K.warn, cur ? 0x90 : 0x48));
                i += qn - 1;
            }
        }
        /* Text */
        if (n + 1 > colors_cap) { colors_cap = n + 256; colors = realloc(colors, colors_cap); }
        lex_line(text + a0, n, line_state[l], colors);
        size_t col = 0;
        for (size_t i = a0; i < a1; ++i) {
            unsigned char c = (unsigned char)text[i];
            if (c == '\t') { col = (col / TAB_COLS + 1) * TAB_COLS; continue; }
            if ((c & 0xc0) == 0x80) continue;
            float px = x0 + col * cw;
            col++;
            if (px + cw < gutter) continue;
            if (px > view_w) break;
            if (c == ' ') continue;
            uint32_t cp = c;
            if (c >= 0xc0) { const char *p = text + i; cp = ui_utf8_next(&p); }
            int t = colors[i - a0];
            ui_glyph_draw(g, t == T_KEY ? mono_bold : mono, cp, px, y + 2, palette[t]);
        }
        ui_clip_pop(g);
    }
    /* Caret */
    if (a->focused && !modal && !(find_open && find_focus)) {
        int on = now - last_input < 530000 || ((now / 530000) & 1) == 0;
        float cx = text_x - scroll_x + caret_x, cy = top + caret_y - scroll_y;
        if (on && cx >= gutter && cy + line_h > top && cy < bottom) ui_fill(g, cx, cy + 1, 2, line_h - 2, K.accent);
    }
    if (!length && !modal)
        ui_text(g, K.body, text_x, top + 4, K.faint, "Empty file. Ctrl+O opens, Ctrl+S saves, Ctrl+F finds.");
    kit_scrollbar(a, g, 90, (ui_rect){ w - SCROLL_W, top, SCROLL_W, view_h }, &scroll_y, content, view_h);

    /* Status bar */
    ui_fill(g, 0, bottom, w, STATUS_H, K.panel);
    ui_fill(g, 0, bottom, w, 1, K.border);
    char right[128];
    if (has_sel()) {
        size_t sl = line_of(s1) - line_of(s0) + 1;
        snprintf(right, sizeof(right), "%lu selected (%lu lines)   Ln %lu, Col %lu   %lu lines   UTF-8  LF",
                 (unsigned long)(s1 - s0), (unsigned long)sl, (unsigned long)cl + 1, (unsigned long)col_of(caret) + 1,
                 (unsigned long)line_count);
    } else
        snprintf(right, sizeof(right), "Ln %lu, Col %lu   %lu lines   UTF-8  LF   %d px", (unsigned long)cl + 1,
                 (unsigned long)col_of(caret) + 1, (unsigned long)line_count, font_sizes[font_index]);
    float rw = ui_text_width(K.small, right);
    ui_text_box(g, K.small, (ui_rect){ w - rw - 14, bottom, rw + 2, STATUS_H }, 0, K.dim, right);
    char left[240];
    int alert = now < message_until && message[0];
    if (alert) snprintf(left, sizeof(left), "%s", message);
    else snprintf(left, sizeof(left), "%s%s", path[0] ? path : "Untitled", modified() ? "  \xe2\x80\xa2 unsaved" : "");
    kit_label(g, K.small, (ui_rect){ 12, bottom, w - rw - 40, STATUS_H }, 0, alert ? K.text : K.dim, left);

    /* Chrome; under a dialog it is drawn with the pointer still hidden. */
    if (find_open) draw_find(a, g, w, TOP_H);
    draw_top(a, g, w);
    if (modal) { kit_input_restore(a, saved); draw_dialog(a, g); }
    update_title();
    int tick = (a->focused && !modal) || dialog == 1 || dialog == 2 || find_focus || (message[0] && now < message_until);
    a->redraw_interval_us = tick ? 265000 : 0;
}

int main(int argc, char **argv) {
    reserve(4096);
    text[0] = 0;
    if (ui_app_init(&app, "Untitled - Edit", 960, 680, 420, 260, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    make_palette();
    if (argc > 1 && argv[1][0]) {
        if (load(argv[1])) {
            emuru_strlcpy(path, argv[1], sizeof(path));
            detect_language();
            say("New file %s", argv[1]);
        }
    }
    update_title();
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
