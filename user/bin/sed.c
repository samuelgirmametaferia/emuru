/* sed - stream editor: s, d, p, q, y, a/i/c, line and /regex/ addresses. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    int a1_line, a2_line;          /* 0 none, -1 last ($) */
    cu_regex *a1_re, *a2_re;
    int negate, range_active, a1_last;
    char cmd;
    cu_regex *re;
    char *replacement, *text;
    int global, print, nth, icase;
    unsigned char ymap[256];
} command;

static command cmds[128];
static int cmd_count;
static int quiet, extended;

static int fail(const char *msg) { cu_error("sed", "%s", msg); return 1; }

static cu_regex *compile(const char *pattern, int icase) {
    const char *err;
    char *owned = extended ? 0 : cu_bre_to_ere(pattern);
    cu_regex *re = cu_regcomp(owned ? owned : pattern, icase, &err);
    free(owned);
    if (!re) cu_error("sed", "bad regex '%s': %s", pattern, err);
    return re;
}

/* Reads up to an unescaped delimiter, unescaping \<delim>. */
static char *until(const char **p, char delim) {
    size_t cap = 64, n = 0;
    char *out = malloc(cap);
    while (**p && **p != delim) {
        if (**p == '\\' && (*p)[1] == delim) ++*p;
        else if (**p == '\\' && (*p)[1]) { out[n++] = '\\'; ++*p; }
        if (n + 2 >= cap) { cap *= 2; out = realloc(out, cap); }
        out[n++] = **p;
        ++*p;
    }
    out[n] = 0;
    if (**p == delim) ++*p;
    return out;
}

static int parse_address(const char **p, int *line, cu_regex **re, int icase_default) {
    (void)icase_default;
    if (**p >= '0' && **p <= '9') { *line = (int)strtol(*p, (char **)p, 10); return 1; }
    if (**p == '$') { *line = -1; ++*p; return 1; }
    if (**p == '/') {
        ++*p;
        char *pat = until(p, '/');
        *re = compile(pat, 0);
        free(pat);
        return *re != 0 ? 1 : -1;
    }
    return 0;
}

static int parse_script(const char *s) {
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == ';') ++s;
        if (!*s) break;
        if (cmd_count >= 128) return fail("too many commands");
        command *c = &cmds[cmd_count];
        memset(c, 0, sizeof(*c));
        int got = parse_address(&s, &c->a1_line, &c->a1_re, 0);
        if (got < 0) return 1;
        if (got && *s == ',') {
            ++s;
            if (parse_address(&s, &c->a2_line, &c->a2_re, 0) <= 0) return fail("bad second address");
        }
        while (*s == ' ') ++s;
        if (*s == '!') { c->negate = 1; ++s; }
        while (*s == ' ') ++s;
        c->cmd = *s ? *s++ : 0;
        switch (c->cmd) {
        case 's': {
            char delim = *s++;
            char *pat = until(&s, delim);
            c->replacement = until(&s, delim);
            while (*s && *s != ';' && *s != '\n' && *s != '}') {
                if (*s == 'g') c->global = 1; else if (*s == 'p') c->print = 1;
                else if (*s == 'i' || *s == 'I') c->icase = 1; else if (*s >= '0' && *s <= '9') c->nth = (int)strtol(s, (char **)&s, 10) - 1;
                if (*s && *s != ';' && *s != '\n') ++s;
            }
            c->re = compile(pat, c->icase);
            free(pat);
            if (!c->re) return 1;
            break;
        }
        case 'y': {
            char delim = *s++;
            char *from = until(&s, delim), *to = until(&s, delim);
            if (strlen(from) != strlen(to)) return fail("y: strings differ in length");
            for (int i = 0; i < 256; ++i) c->ymap[i] = (unsigned char)i;
            for (size_t i = 0; from[i]; ++i) c->ymap[(unsigned char)from[i]] = (unsigned char)to[i];
            free(from); free(to);
            break;
        }
        case 'a': case 'i': case 'c':
            if (*s == '\\') ++s;
            while (*s == ' ') ++s;
            { const char *e = s; while (*e && *e != '\n') ++e; c->text = strndup(s, (size_t)(e - s)); s = e; }
            break;
        case 'd': case 'p': case 'q': case 'n': case '=': case 'l': break;
        default: return fail("unknown command");
        }
        ++cmd_count;
    }
    return 0;
}

static int addr_match(command *c, long line_no, const char *text, int is_last) {
    int match = 1;
    if (c->a1_line || c->a1_re) {
        if (!c->a2_line && !c->a2_re) {
            match = c->a1_re ? cu_regexec(c->a1_re, text, 0, 0) : (c->a1_line == -1 ? is_last : line_no == c->a1_line);
        } else if (c->range_active) {
            match = 1;
            if (c->a2_re ? cu_regexec(c->a2_re, text, 0, 0) : (c->a2_line == -1 ? is_last : line_no >= c->a2_line)) c->range_active = 0;
        } else {
            int start = c->a1_re ? cu_regexec(c->a1_re, text, 0, 0) : (c->a1_line == -1 ? is_last : line_no == c->a1_line);
            match = start;
            if (start && !(c->a2_line && !c->a2_re && c->a2_line != -1 && c->a2_line <= line_no)) c->range_active = 1;
        }
    }
    return c->negate ? !match : match;
}

static char *substitute(command *c, const char *line, int *changed) {
    size_t cap = strlen(line) * 2 + 64, n = 0;
    char *out = malloc(cap);
    size_t pos = 0;
    int count = 0, m[CU_RE_GROUPS * 2];
    *changed = 0;
#define PUT(ch) do { if (n + 2 >= cap) { cap *= 2; out = realloc(out, cap); } out[n++] = (char)(ch); } while (0)
    while (line[pos] || pos == 0) {
        if (!cu_regexec(c->re, line, pos, m)) break;
        for (int i = (int)pos; i < m[0]; ++i) PUT(line[i]);
        if (count++ >= c->nth) {
            *changed = 1;
            for (const char *r = c->replacement; *r; ++r) {
                if (*r == '&') { for (int i = m[0]; i < m[1]; ++i) PUT(line[i]); }
                else if (*r == '\\' && r[1] >= '1' && r[1] <= '9') {
                    int g = r[1] - '0'; ++r;
                    if (m[g * 2] >= 0) for (int i = m[g * 2]; i < m[g * 2 + 1]; ++i) PUT(line[i]);
                } else if (*r == '\\' && r[1] == 'n') { PUT('\n'); ++r; }
                else if (*r == '\\' && r[1]) { PUT(r[1]); ++r; }
                else PUT(*r);
            }
        } else for (int i = m[0]; i < m[1]; ++i) PUT(line[i]);
        if (m[1] == m[0]) { if (line[m[1]]) PUT(line[m[1]]); pos = (size_t)m[1] + 1; }
        else pos = (size_t)m[1];
        if (*changed && !c->global) break;
        if (pos > strlen(line)) break;
    }
    if (pos <= strlen(line)) for (size_t i = pos; line[i]; ++i) PUT(line[i]);
    out[n] = 0;
    return out;
#undef PUT
}

static int process(FILE *f, int in_place_dummy) {
    (void)in_place_dummy;
    char *line = 0, *next = 0;
    size_t cap = 0, ncap = 0;
    long len, nlen, line_no = 0;
    int quit = 0;
    len = cu_read_line(&line, &cap, f);
    while (len > 0 && !quit) {
        nlen = cu_read_line(&next, &ncap, f);
        int is_last = nlen <= 0;
        if (line[len - 1] == '\n') line[--len] = 0;
        char *pattern = strdup(line);
        ++line_no;
        int deleted = 0;
        for (int i = 0; i < cmd_count && !deleted; ++i) {
            command *c = &cmds[i];
            if (!addr_match(c, line_no, pattern, is_last)) continue;
            switch (c->cmd) {
            case 's': {
                int changed;
                char *out = substitute(c, pattern, &changed);
                free(pattern);
                pattern = out;
                if (changed && c->print) puts(pattern);
                break;
            }
            case 'y': for (char *p = pattern; *p; ++p) *p = (char)c->ymap[(unsigned char)*p]; break;
            case 'd': deleted = 1; break;
            case 'p': puts(pattern); break;
            case 'q': quit = 1; break;
            case '=': printf("%ld\n", line_no); break;
            case 'i': puts(c->text); break;
            case 'a': break;
            case 'c': puts(c->text); deleted = 1; break;
            default: break;
            }
        }
        if (!deleted && !quiet) puts(pattern);
        for (int i = 0; i < cmd_count && !deleted; ++i)
            if (cmds[i].cmd == 'a' && addr_match(&cmds[i], line_no, pattern, is_last)) puts(cmds[i].text);
        free(pattern);
        char *swap = line; line = next; next = swap;
        size_t sc = cap; cap = ncap; ncap = sc;
        len = nlen;
    }
    free(line); free(next);
    return 0;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: sed [-nE] [-e SCRIPT] [SCRIPT] [file...]\n  s/RE/TEXT/[gpiN]  d  p  q  =  y/ABC/abc/  a|i|c TEXT   addresses: N  $  /RE/  A,B  !\n")) return 0;
    char *script = 0;
    int c;
    while ((c = cu_getopt(argc, argv, "nEre:")) != -1) {
        if (c == 'n') quiet = 1; else if (c == 'E' || c == 'r') extended = 1;
        else if (c == 'e') {
            if (!script) script = strdup(cu_optarg);
            else { script = realloc(script, strlen(script) + strlen(cu_optarg) + 2); strcat(script, "\n"); strcat(script, cu_optarg); }
        } else return 2;
    }
    if (!script) {
        if (cu_optind >= argc) { cu_error("sed", "no script specified"); return 2; }
        script = argv[cu_optind++];
    }
    if (parse_script(script)) return 1;
    if (cu_optind == argc) argv[argc++] = (char *)"-";
    int status = 0;
    for (int i = cu_optind; i < argc; ++i) {
        FILE *f = cu_open_input(argv[i], "sed");
        if (!f) { status = 2; continue; }
        process(f, 0);
        if (f != stdin) fclose(f);
    }
    return status;
}
