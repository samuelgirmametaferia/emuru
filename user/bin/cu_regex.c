/* Regular expressions for grep, sed, find and the shell.
 *
 * The pattern compiles to linked node sequences and is matched by
 * backtracking with continuations (needed for back-references). The hot
 * case -- a quantified single character set such as `.*`, `[a-z]+`, `x?` --
 * is matched iteratively: count the greedy run, then try the continuation
 * from longest to shortest. Recursion depth therefore grows with pattern
 * nesting, not with line length. */
#include "cu.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum { N_SET, N_BOL, N_EOL, N_WORDB, N_NWORDB, N_GSTART, N_GEND, N_ALT, N_REP, N_BACKREF, N_NOP };

typedef struct node node;
struct node {
    int type;
    int min, max, greedy, group;
    unsigned char set[32];
    node *next;
    node *child;          /* N_REP body */
    node **alts;          /* N_ALT sequences */
    int alt_count;
};

struct cu_regex {
    node *nodes;
    int used, capacity;
    node *start;
    int icase, anchored;
    const char *p;        /* parse cursor */
    const char *error;
    int groups;
};

typedef struct { node *head, *tail; } seq;

static node *new_node(cu_regex *re, int type) {
    if (re->used >= re->capacity) { re->error = "pattern too complex"; return 0; }
    node *n = &re->nodes[re->used++];
    memset(n, 0, sizeof(*n));
    n->type = type;
    return n;
}

static void set_add(unsigned char *set, int c) { set[(unsigned char)c >> 3] |= (unsigned char)(1u << (c & 7)); }
static int set_has(const unsigned char *set, int c) { return set[(unsigned char)c >> 3] & (1u << (c & 7)); }

static void set_class(unsigned char *set, int kind) {
    for (int c = 0; c < 256; ++c) {
        int in = 0;
        switch (kind) {
        case 'd': in = isdigit(c); break;
        case 'w': in = isalnum(c) || c == '_'; break;
        case 's': in = c == ' ' || (c >= '\t' && c <= '\r'); break;
        case 'a': in = isalpha(c); break;
        case 'A': in = isalnum(c); break;
        case 'u': in = isupper(c); break;
        case 'l': in = islower(c); break;
        case 'p': in = ispunct(c); break;
        case 'x': in = isxdigit(c); break;
        case 'b': in = c == ' ' || c == '\t'; break;
        case 'c': in = c < 32 || c == 127; break;
        case 'g': in = c > 32 && c < 127; break;
        case 'r': in = c >= 32 && c < 127; break;
        default: break;
        }
        if (in) set_add(set, c);
    }
}

static void set_invert(unsigned char *set) { for (int i = 0; i < 32; ++i) set[i] = (unsigned char)~set[i]; }

static void set_fold(unsigned char *set) {
    for (int c = 'a'; c <= 'z'; ++c) {
        if (set_has(set, c) || set_has(set, toupper(c))) { set_add(set, c); set_add(set, toupper(c)); }
    }
}

static int escape_class(int c) {
    switch (c) {
    case 'd': case 'D': return 'd';
    case 'w': case 'W': return 'w';
    case 's': case 'S': return 's';
    default: return 0;
    }
}

static int escape_char(int c) {
    switch (c) { case 'n': return '\n'; case 't': return '\t'; case 'r': return '\r'; default: return c; }
}

static int parse_bracket(cu_regex *re, unsigned char *set) {
    const char *p = re->p;           /* just after '[' */
    int negate = 0;
    if (*p == '^') { negate = 1; ++p; }
    int first = 1;
    while (*p && (first || *p != ']')) {
        first = 0;
        if (p[0] == '[' && p[1] == ':') {
            static const struct { const char *name; int kind; } names[] = {
                { "alpha", 'a' }, { "digit", 'd' }, { "alnum", 'A' }, { "upper", 'u' }, { "lower", 'l' },
                { "space", 's' }, { "punct", 'p' }, { "xdigit", 'x' }, { "blank", 'b' }, { "cntrl", 'c' },
                { "graph", 'g' }, { "print", 'r' }, { "word", 'w' },
            };
            const char *end = strstr(p + 2, ":]");
            if (!end) { re->error = "unterminated [:class:]"; return -1; }
            size_t len = (size_t)(end - (p + 2));
            int kind = 0;
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
                if (strlen(names[i].name) == len && !strncmp(names[i].name, p + 2, len)) kind = names[i].kind;
            if (!kind) { re->error = "unknown character class"; return -1; }
            set_class(set, kind);
            p = end + 2;
            continue;
        }
        int c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            int e = (unsigned char)*p++;
            int k = escape_class(e);
            if (k) {
                unsigned char tmp[32] = { 0 };
                set_class(tmp, k);
                if (isupper(e)) set_invert(tmp);
                for (int i = 0; i < 32; ++i) set[i] |= tmp[i];
                continue;
            }
            c = escape_char(e);
        }
        if (p[0] == '-' && p[1] && p[1] != ']') {
            int hi = (unsigned char)p[1];
            p += 2;
            if (hi == '\\' && *p) hi = escape_char((unsigned char)*p++);
            for (int x = c; x <= hi; ++x) set_add(set, x);
        } else {
            set_add(set, c);
        }
    }
    if (*p != ']') { re->error = "unterminated [ ]"; return -1; }
    re->p = p + 1;
    if (re->icase) set_fold(set);
    if (negate) { set_invert(set); set[0] &= (unsigned char)~(1u << '\n'); }
    return 0;
}

static seq parse_alt(cu_regex *re);

static seq single(node *n) { return (seq){ n, n }; }

static seq parse_atom(cu_regex *re) {
    seq none = { 0, 0 };
    int c = (unsigned char)*re->p;
    node *n;
    switch (c) {
    case '(': {
        ++re->p;
        int lazy_group = 0;
        if (re->p[0] == '?' && re->p[1] == ':') { re->p += 2; lazy_group = 1; }
        int index = lazy_group ? 0 : ++re->groups;
        seq inner = parse_alt(re);
        if (re->error) return none;
        if (*re->p != ')') { re->error = "missing )"; return none; }
        ++re->p;
        if (lazy_group || index >= CU_RE_GROUPS) return inner;
        node *s = new_node(re, N_GSTART), *e = new_node(re, N_GEND);
        if (!s || !e) return none;
        s->group = e->group = index;
        s->next = inner.head;
        inner.tail->next = e;
        return (seq){ s, e };
    }
    case '[':
        ++re->p;
        if (!(n = new_node(re, N_SET))) return none;
        if (parse_bracket(re, n->set)) return none;
        return single(n);
    case '.':
        ++re->p;
        if (!(n = new_node(re, N_SET))) return none;
        memset(n->set, 0xff, sizeof(n->set));
        n->set[0] &= (unsigned char)~(1u << '\n');
        return single(n);
    case '^': ++re->p; return single(new_node(re, N_BOL));
    case '$': ++re->p; return single(new_node(re, N_EOL));
    case '\\': {
        int e = (unsigned char)re->p[1];
        if (!e) { re->error = "trailing backslash"; return none; }
        re->p += 2;
        if (e == 'b') return single(new_node(re, N_WORDB));
        if (e == 'B') return single(new_node(re, N_NWORDB));
        if (e >= '1' && e <= '9') {
            if (!(n = new_node(re, N_BACKREF))) return none;
            n->group = e - '0';
            return single(n);
        }
        if (!(n = new_node(re, N_SET))) return none;
        int k = escape_class(e);
        if (k) { set_class(n->set, k); if (isupper(e)) set_invert(n->set); }
        else { set_add(n->set, escape_char(e)); if (re->icase) set_fold(n->set); }
        return single(n);
    }
    default:
        ++re->p;
        if (!(n = new_node(re, N_SET))) return none;
        set_add(n->set, c);
        if (re->icase) set_fold(n->set);
        return single(n);
    }
}

static seq parse_seq(cu_regex *re) {
    seq out = single(new_node(re, N_NOP));
    if (!out.head) return out;
    while (*re->p && *re->p != '|' && *re->p != ')' && !re->error) {
        seq atom = parse_atom(re);
        if (re->error || !atom.head) break;
        int min = -1, max = -1;
        char q = *re->p;
        if (q == '*') { min = 0; max = -1; ++re->p; }
        else if (q == '+') { min = 1; max = -1; ++re->p; }
        else if (q == '?') { min = 0; max = 1; ++re->p; }
        else if (q == '{' && isdigit((unsigned char)re->p[1])) {
            char *end;
            min = (int)strtol(re->p + 1, &end, 10);
            max = min;
            if (*end == ',') { ++end; max = isdigit((unsigned char)*end) ? (int)strtol(end, &end, 10) : -1; }
            if (*end != '}' || (max >= 0 && max < min)) { re->error = "bad {m,n}"; break; }
            re->p = end + 1;
        }
        if (min >= 0) {
            node *rep = new_node(re, N_REP);
            if (!rep) break;
            rep->min = min;
            rep->max = max;
            rep->greedy = 1;
            if (*re->p == '?') { rep->greedy = 0; ++re->p; }
            rep->child = atom.head;
            atom.tail->next = 0;
            atom = single(rep);
        }
        out.tail->next = atom.head;
        out.tail = atom.tail;
    }
    return out;
}

static seq parse_alt(cu_regex *re) {
    seq first = parse_seq(re);
    if (re->error || *re->p != '|') return first;
    node *alt = new_node(re, N_ALT);
    if (!alt) return first;
    alt->alts = malloc(sizeof(node *) * 64);
    if (!alt->alts) { re->error = "out of memory"; return first; }
    alt->alts[alt->alt_count++] = first.head;
    while (*re->p == '|' && !re->error) {
        ++re->p;
        seq next = parse_seq(re);
        if (alt->alt_count < 64) alt->alts[alt->alt_count++] = next.head;
    }
    return single(alt);
}

cu_regex *cu_regcomp(const char *pattern, int icase, const char **error) {
    cu_regex *re = calloc(1, sizeof(*re));
    if (!re) { if (error) *error = "out of memory"; return 0; }
    re->capacity = (int)strlen(pattern) * 3 + 16;
    re->nodes = calloc((size_t)re->capacity, sizeof(node));
    re->icase = icase;
    re->p = pattern;
    if (!re->nodes) { free(re); if (error) *error = "out of memory"; return 0; }
    seq all = parse_alt(re);
    if (!re->error && *re->p) re->error = "unmatched )";
    if (re->error) {
        if (error) *error = re->error;
        cu_regfree(re);
        return 0;
    }
    re->start = all.head;
    node *first = re->start;
    while (first && first->type == N_NOP) first = first->next;
    re->anchored = first && first->type == N_BOL;
    return re;
}

void cu_regfree(cu_regex *re) {
    if (!re) return;
    for (int i = 0; i < re->used; ++i) free(re->nodes[i].alts);
    free(re->nodes);
    free(re);
}

/* ---- matcher ------------------------------------------------------------- */
typedef struct cont cont;
struct cont { node *n; int count, start, rep; const cont *up; };

typedef struct {
    const char *text;
    int length;
    int caps[CU_RE_GROUPS * 2];
    int end;
    int icase;
    int steps;
} state;

static int run(state *st, node *n, int i, const cont *k);

static int is_word(state *st, int i) {
    if (i < 0 || i >= st->length) return 0;
    int c = (unsigned char)st->text[i];
    return isalnum(c) || c == '_';
}

static int repeat(state *st, node *n, int count, int i, const cont *k) {
    int more = n->max < 0 || count < n->max;
    if (n->greedy) {
        if (more) {
            cont c = { n, count, i, 1, k };
            if (run(st, n->child, i, &c)) return 1;
        }
        return count >= n->min && run(st, n->next, i, k);
    }
    if (count >= n->min && run(st, n->next, i, k)) return 1;
    if (!more) return 0;
    cont c = { n, count, i, 1, k };
    return run(st, n->child, i, &c);
}

static int run(state *st, node *n, int i, const cont *k) {
    if (++st->steps > 2000000) return 0;   /* pathological pattern guard */
    for (;;) {
        if (!n) {
            if (!k) { st->end = i; return 1; }
            if (k->rep) {
                if (i == k->start) return k->count + 1 >= k->n->min && run(st, k->n->next, i, k->up);
                return repeat(st, k->n, k->count + 1, i, k->up);
            }
            n = k->n; k = k->up;
            continue;
        }
        switch (n->type) {
        case N_NOP: n = n->next; continue;
        case N_SET:
            if (i >= st->length || !set_has(n->set, (unsigned char)st->text[i])) return 0;
            ++i; n = n->next; continue;
        case N_BOL:
            if (i != 0 && st->text[i - 1] != '\n') return 0;
            n = n->next; continue;
        case N_EOL:
            if (i != st->length && st->text[i] != '\n') return 0;
            n = n->next; continue;
        case N_WORDB:
        case N_NWORDB: {
            int boundary = is_word(st, i - 1) != is_word(st, i);
            if (boundary != (n->type == N_WORDB)) return 0;
            n = n->next; continue;
        }
        case N_GSTART: {
            int saved = st->caps[n->group * 2];
            st->caps[n->group * 2] = i;
            if (run(st, n->next, i, k)) return 1;
            st->caps[n->group * 2] = saved;
            return 0;
        }
        case N_GEND: {
            int saved = st->caps[n->group * 2 + 1];
            st->caps[n->group * 2 + 1] = i;
            if (run(st, n->next, i, k)) return 1;
            st->caps[n->group * 2 + 1] = saved;
            return 0;
        }
        case N_BACKREF: {
            int s = st->caps[n->group * 2], e = st->caps[n->group * 2 + 1];
            if (s < 0 || e < s) return 0;
            int len = e - s;
            if (i + len > st->length) return 0;
            for (int j = 0; j < len; ++j) {
                int a = (unsigned char)st->text[s + j], b = (unsigned char)st->text[i + j];
                if (st->icase ? tolower(a) != tolower(b) : a != b) return 0;
            }
            i += len; n = n->next; continue;
        }
        case N_ALT: {
            cont c = { n->next, 0, 0, 0, k };
            const cont *after = n->next ? &c : k;
            for (int a = 0; a < n->alt_count; ++a)
                if (run(st, n->alts[a], i, after)) return 1;
            return 0;
        }
        case N_REP: {
            node *body = n->child;
            if (body && body->type == N_SET && !body->next) {
                /* Iterative single-set repeat: no recursion per character. */
                int limit = n->max < 0 ? st->length - i : n->max;
                int run_length = 0;
                while (run_length < limit && i + run_length < st->length &&
                       set_has(body->set, (unsigned char)st->text[i + run_length])) ++run_length;
                if (run_length < n->min) return 0;
                if (n->greedy) {
                    for (int m = run_length; m >= n->min; --m)
                        if (run(st, n->next, i + m, k)) return 1;
                } else {
                    for (int m = n->min; m <= run_length; ++m)
                        if (run(st, n->next, i + m, k)) return 1;
                }
                return 0;
            }
            return repeat(st, n, 0, i, k);
        }
        default: return 0;
        }
    }
}

int cu_regexec(cu_regex *re, const char *text, size_t start, int match[CU_RE_GROUPS * 2]) {
    state st;
    st.text = text;
    st.length = (int)strlen(text);
    st.icase = re->icase;
    for (int i = (int)start; i <= st.length; ++i) {
        if (re->anchored && i != 0 && text[i - 1] != '\n') continue;
        for (int g = 0; g < CU_RE_GROUPS * 2; ++g) st.caps[g] = -1;
        st.steps = 0;
        if (run(&st, re->start, i, 0)) {
            st.caps[0] = i;
            st.caps[1] = st.end;
            if (match) memcpy(match, st.caps, sizeof(st.caps));
            return 1;
        }
    }
    return 0;
}

char *cu_bre_to_ere(const char *pattern) {
    size_t n = strlen(pattern);
    char *out = malloc(n * 2 + 1);
    if (!out) return 0;
    size_t o = 0;
    for (size_t i = 0; i < n; ++i) {
        char c = pattern[i];
        if (c == '[') {                         /* copy bracket expressions verbatim */
            size_t j = i + 1;
            if (pattern[j] == '^') ++j;
            if (pattern[j] == ']') ++j;
            while (j < n && pattern[j] != ']') {
                if (pattern[j] == '[' && pattern[j + 1] == ':') { const char *e = strstr(pattern + j, ":]"); if (e) j = (size_t)(e - pattern) + 1; }
                ++j;
            }
            while (i <= j && i < n) out[o++] = pattern[i++];
            --i;
            continue;
        }
        if (c == '\\' && i + 1 < n) {
            char e = pattern[++i];
            if (strchr("(){}|+?", e)) out[o++] = e;
            else { out[o++] = '\\'; out[o++] = e; }
            continue;
        }
        if (strchr("(){}|+?", c)) { out[o++] = '\\'; out[o++] = c; continue; }
        if (c == '*' && (o == 0 || (o == 1 && out[0] == '^'))) { out[o++] = '\\'; out[o++] = '*'; continue; }
        out[o++] = c;
    }
    out[o] = 0;
    return out;
}
