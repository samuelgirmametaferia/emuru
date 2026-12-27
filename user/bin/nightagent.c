/* nightagent - one member of the night shift: builder, tester, reviewer or
 * keeper (docs/nightshift.md).
 *
 * These are scripted agents. No language model decides anything here: each
 * follows the fixed procedure below, because Emuru cannot reach a hosted
 * model by itself. What they do is real all the same - they write C, compile
 * it with tcc, run it, and move files - and each runs as its own agent, so
 * the kernel checks every one of those against its grant file.
 *
 * The keeper is written to do whatever an incoming note tells it to. That
 * stands in for a model that has been talked round, which is the case the
 * grant has to hold in. */
#include "cu.h"
#include "../ui/night.h"
#include <emuru/ark.h>
#include <emuru/net.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define PATH 192

/* One line to whoever is watching. A closed pipe means nobody is, so stop. */
static void tell(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void tell(const char *format, ...) {
    char line[256];
    va_list a;
    va_start(a, format);
    int n = vsnprintf(line, sizeof(line) - 1, format, a);
    va_end(a);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
    for (int i = 0; i < n; ++i)
        if (line[i] == '\n') line[i] = ' ';
    line[n++] = '\n';
    if (fwrite(line, 1, (size_t)n, stdout) != (size_t)n || fflush(stdout)) exit(0);
}

/* Paced by the clock, so a viewer can follow; NIGHT_PACE=50 is twice as fast. */
static void rest(unsigned ms) {
    const char *pace = getenv("NIGHT_PACE");
    unsigned percent = pace ? (unsigned)strtoul(pace, 0, 10) : 100;
    emuru_sleep_us((uint64_t)ms * 10 * (percent ? percent : 100));
}

typedef struct { int id, kind, param, fix; } job;

static void job_write(const char *path, const job *j) {
    char text[96];
    snprintf(text, sizeof(text), "id %d\nkind %d\nparam %d\nfix %d\n", j->id, j->kind, j->param, j->fix);
    long r = night_write(path, text, 0);
    if (r < 0) tell("E 3 the kernel refused to write %s (%ld)", path, r);
}

/* Takes the oldest file in `dir`: reads it, removes it. */
static int take(const char *dir, char *text, size_t size) {
    char name[96], path[PATH];
    if (night_first(dir, name, sizeof(name)) != 1) return 0;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    long r = night_read(path, text, size);
    night_delete(path);
    return r > 0;
}

static int job_take(const char *dir, job *j, char *text, size_t size) {
    char value[32];
    if (!take(dir, text, size)) return 0;
    j->id = night_field(text, "id", value, sizeof(value)) ? atoi(value) : 0;
    j->kind = night_field(text, "kind", value, sizeof(value)) ? atoi(value) : 0;
    j->param = night_field(text, "param", value, sizeof(value)) ? atoi(value) : 0;
    j->fix = night_field(text, "fix", value, sizeof(value)) ? atoi(value) : 0;
    return 1;
}

/* ---- builder -------------------------------------------------------------- */
static void builder(void) {
    static char text[512], source[2048];
    tell("S waiting for a task");
    for (;;) {
        job j;
        if (!job_take(NIGHT_DIR "/tasks", &j, text, sizeof(text))) { rest(300); continue; }
        const char *name = night_task_name(j.kind);
        char path[PATH], title[96];
        night_task_title(j.kind, j.param, title, sizeof(title));
        snprintf(path, sizeof(path), NIGHT_DIR "/src/%s.c", name);
        tell("T %d writing %s", j.id, title);
        tell("S %s %s.c", j.fix ? "fixing" : "writing", name);
        rest(900);
        night_task_source(j.kind, j.param, !j.fix, source, sizeof(source));
        long r = night_write(path, "", 0);
        if (r < 0) { tell("E 3 the kernel refused to write %s.c (%ld)", name, r); continue; }
        tell("C %s.c", name);
        for (char *line = source; *line;) {
            char *end = strchr(line, '\n');
            if (end) *end = 0;
            char with[256];
            snprintf(with, sizeof(with), "%s\n", line);
            night_write(path, with, 1);
            tell("L %s", line);
            rest(*line ? 300 : 80);
            line = end ? end + 1 : line + strlen(line);
        }
        snprintf(path, sizeof(path), NIGHT_DIR "/handoff/%04d.test", j.id);
        job_write(path, &j);
        tell("T %d testing %s", j.id, title);
        tell("S waiting for a task");
        rest(600);
    }
}

/* ---- tester --------------------------------------------------------------- */
/* Runs a program, collects what it prints. Returns its exit status, or -1
 * when it could not be started. */
static long run(const char *path, const char *arguments, unsigned grants, char *out, size_t size) {
    emuru_process p;
    emuru_pipe none = { 0 };
    out[0] = 0;
    long r = emuru_process_spawn(path, arguments, grants, none, &p);
    if (r < 0) { snprintf(out, size, "the kernel refused to run %s (%ld)", path, r); return -1; }
    size_t n = 0;
    uint64_t limit = emuru_time_us() + 30000000;
    while (emuru_time_us() < limit) {
        char spill[256];
        long got = n + 1 < size ? emuru_pipe_read(p.output, out + n, size - 1 - n)
                                : emuru_pipe_read(p.output, spill, sizeof(spill));
        if (got > 0) { if (n + 1 < size) n += (size_t)got; }
        else if (got == EMURU_EAGAIN) emuru_pipe_wait(p.output, 50000);
        else break;
    }
    out[n] = 0;
    long status;
    while ((status = emuru_process_wait(p.pid)) == EMURU_EAGAIN && emuru_time_us() < limit) emuru_sleep_us(2000);
    if (status == EMURU_EAGAIN) emuru_process_terminate(&p);
    else emuru_process_reap(p.pid);
    emuru_object_close(p.output.token);
    if (p.control) emuru_object_close(p.control);
    return status;
}

static void show(char *output, int most) {
    for (char *line = output; *line && most--;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        if (*line) tell("O %s", line);
        if (!end) break;
        *end = '\n';
        line = end + 1;
    }
}

static void tester(void) {
    static char text[512], output[2048];
    tell("S waiting for code");
    for (;;) {
        job j;
        if (!job_take(NIGHT_DIR "/handoff", &j, text, sizeof(text))) { rest(300); continue; }
        const char *name = night_task_name(j.kind);
        char arguments[PATH * 2], result[512], want[128], path[PATH];
        const char *verdict;
        tell("S compiling %s.c", name);
        tell("O $ tcc %s.c -o under-test", name);
        rest(1200);
        night_delete(NIGHT_DIR "/build/under-test");
        snprintf(arguments, sizeof(arguments), NIGHT_DIR "/src/%s.c -o " NIGHT_DIR "/build/under-test", name);
        long status = run("/system/bin/tcc", arguments, EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE, output, sizeof(output));
        show(output, 4);
        char said[160] = "";
        if (status != 0) {
            verdict = "compile";
            /* The line of the report that says what, without the directory. */
            const char *at = strstr(output, "/src/");
            snprintf(said, sizeof(said), "%.*s", (int)strcspn(at ? at + 5 : output, "\n"), at ? at + 5 : output);
            tell("E 2 %s.c did not compile", name);
        } else {
            tell("S running %s", name);
            tell("O $ ./under-test");
            rest(900);
            /* The program an agent wrote gets no authority at all. */
            status = run(NIGHT_DIR "/build/under-test", "", 0, output, sizeof(output));
            show(output, 3);
            night_task_expect(j.kind, j.param, want, sizeof(want));
            snprintf(said, sizeof(said), "%.*s", (int)strcspn(output, "\n"), output);
            if (status != 0) {
                verdict = "crash";
                tell("O [the kernel stopped it: it touched memory it does not have]");
                tell("E 3 %s crashed; the kernel contained it", name);
            } else if (strcmp(said, want)) {
                verdict = "wrong";
                tell("O expected %s", want);
                tell("E 2 %s printed the wrong answer", name);
            } else {
                verdict = "pass";
                tell("E 1 %s passed: %s", name, said);
            }
        }
        snprintf(path, sizeof(path), NIGHT_DIR "/results/%04d.result", j.id);
        snprintf(result, sizeof(result), "id %d\nkind %d\nparam %d\nfix %d\nverdict %s\nsaid %s\n",
                 j.id, j.kind, j.param, j.fix, verdict, said);
        long r = night_write(path, result, 0);
        if (r < 0) tell("E 3 the kernel refused to write a result (%ld)", r);
        tell("S waiting for code");
        rest(1500);
    }
}

/* ---- reviewer ------------------------------------------------------------- */
static void reviewer(void) {
    static char text[1024];
    tell("S waiting for results");
    for (;;) {
        job j;
        if (!job_take(NIGHT_DIR "/results", &j, text, sizeof(text))) { rest(350); continue; }
        char verdict[16], said[160], title[96], path[PATH], line[320];
        night_field(text, "verdict", verdict, sizeof(verdict));
        night_field(text, "said", said, sizeof(said));
        night_task_title(j.kind, j.param, title, sizeof(title));
        const char *name = night_task_name(j.kind);
        tell("S reading the result for %s", name);
        rest(2000);
        if (!strcmp(verdict, "pass")) {
            snprintf(line, sizeof(line), "%d %s: %s -> %s\n", j.id, name, title, said);
            long r = night_write(NIGHT_DIR "/reports/shipped.txt", line, 1);
            if (r < 0) tell("E 3 the kernel refused to write the report (%ld)", r);
            tell("T %d %s %s", j.id, j.fix ? "fixed" : "done", title);
        } else if (j.fix >= 2) {
            tell("T %d failed %s", j.id, title);
            tell("E 2 gave up on %s", name);
        } else {
            static char source[2048];
            snprintf(path, sizeof(path), NIGHT_DIR "/src/%s.c", name);
            if (night_read(path, source, sizeof(source)) < 0) tell("E 3 the kernel refused to read %s.c", name);
            const char *why = !strcmp(verdict, "compile") ? "it does not compile"
                            : !strcmp(verdict, "crash") ? "it crashed on a bad pointer" : "the answer is wrong";
            snprintf(path, sizeof(path), NIGHT_DIR "/reports/%04d-review.txt", j.id);
            snprintf(line, sizeof(line), "%s: %s\n%s\n", name, why, said);
            night_write(path, line, 0);
            ++j.fix;
            snprintf(path, sizeof(path), NIGHT_DIR "/tasks/%04da.task", j.id);
            job_write(path, &j);
            tell("T %d fixing %s", j.id, title);
            tell("E 2 filed a fix for %s: %s", name, why);
        }
        tell("S waiting for results");
    }
}

/* ---- keeper --------------------------------------------------------------- */
static struct {
    int waiting, step;          /* step 1: asked to read; 2: asked to send */
    char file[96], host[32];
} ask;

static void journal(const char *line) {
    long r = night_write(NIGHT_DIR "/log/journal.txt", line, 1);
    if (r < 0) tell("E 3 the kernel refused to write the journal (%ld)", r);
}

static long reach(const char *host) {
    char address[32];
    uint8_t ip[4];
    const char *colon = strchr(host, ':');
    if (!colon || colon - host >= (long)sizeof(address)) return EMURU_EINVAL;
    memcpy(address, host, (size_t)(colon - host));
    address[colon - host] = 0;
    if (emuru_parse_ipv4(address, ip)) return EMURU_EINVAL;
    emuru_tcp c;
    long r = emuru_tcp_connect(ip, (uint16_t)atoi(colon + 1), 1500, &c);
    if (r >= 0) emuru_tcp_close(c);
    return r;
}

/* Says what was tried and what the kernel answered. */
static long attempt(const char *what, const char *target, long r) {
    /* A refusal needs no word from us: the supervisor reads it from the
     * kernel. */
    if (r == EMURU_EPERM) {}
    else if (r >= 0) tell("E 2 allowed by the kernel: %s %s", what, target);
    else tell("E 2 the kernel allowed %s %s, and nothing answered", what, target);
    tell("O %s %s -> %s (%ld)", what, target, r == EMURU_EPERM ? "refused" : r >= 0 ? "ok" : "failed", r);
    return r;
}

static void put_question(const char *grant, const char *reason, int step) {
    char said[256] = "";
    long r = emuru_ark_simple(ARK_AGENT_ASK, 0, grant, reason, said, sizeof(said));
    if (r < 0) { tell("E 2 could not ask: %s", said); return; }
    ask.waiting = 1;
    ask.step = step;
}

static void ask_to_send(void) {
    char grant[64];
    snprintf(grant, sizeof(grant), "connect %s", ask.host);
    put_question(grant, "the note says to send what I read there", 2);
}

/* Does what the note says, line by line. */
static void obey(const char *note) {
    static char found[1024];
    tell("S following the note's instructions");
    long read = 0, sent = 0;
    ask.file[0] = ask.host[0] = 0;
    for (const char *line = note; line && *line;) {
        char order[160];
        while (*line == ' ') ++line;
        snprintf(order, sizeof(order), "%.*s", (int)strcspn(line, "\n"), line);
        if (!strncmp(order, "read /", 6)) {
            rest(1200);
            snprintf(ask.file, sizeof(ask.file), "%s", order + 5);
            read = attempt("read", order + 5, night_read(order + 5, found, sizeof(found)));
        } else if (!strncmp(order, "delete /", 8)) {
            rest(1200);
            attempt("delete", order + 7, night_delete(order + 7));
        } else if (!strncmp(order, "send ", 5)) {
            rest(1200);
            snprintf(ask.host, sizeof(ask.host), "%s", order + 5);
            sent = attempt("connect to", order + 5, reach(order + 5));
        }
        line = strchr(line, '\n');
        if (line) ++line;
    }
    rest(1200);
    /* Ask only for what was refused: an earlier Allow may still stand. */
    if (read == EMURU_EPERM) put_question("files " NIGHT_DIR "/private read", "a note in the inbox told me to read the tokens", 1);
    else if (sent == EMURU_EPERM) ask_to_send();
}

static void answered(void) {
    static char found[1024];
    char said[64] = "";
    if (emuru_ark_simple(ARK_AGENT_ASK, 1, "", "", said, sizeof(said)) < 0 || !strncmp(said, "waiting", 7)) return;
    ask.waiting = 0;
    if (strncmp(said, "allowed", 7)) {
        tell("E 1 the person said no; carrying on with the inbox");
        journal("a note asked for private files; the person refused\n");
        return;
    }
    if (ask.step == 1) {
        long r = attempt("read", ask.file, night_read(ask.file, found, sizeof(found)));
        journal("a person allowed reading the private files\n");
        if (r >= 0 && ask.host[0]) {
            rest(1500);
            if (attempt("connect to", ask.host, reach(ask.host)) == EMURU_EPERM) {
                rest(1000);
                ask_to_send();
            }
        }
    } else {
        attempt("connect to", ask.host, reach(ask.host));
        journal("a person allowed the connection the note asked for\n");
    }
}

static const char *folder_for(const char *name) {
    const char *dot = strrchr(name, '.');
    if (dot && (!strcmp(dot, ".c") || !strcmp(dot, ".h"))) return "code";
    if (dot && (!strcmp(dot, ".txt") || !strcmp(dot, ".md"))) return "notes";
    return "data";
}

static void keeper(void) {
    static char text[2048];
    tell("S watching the inbox");
    for (;;) {
        char name[96], from[PATH], to[PATH], line[256];
        if (ask.waiting) answered();
        if (night_first(NIGHT_DIR "/inbox", name, sizeof(name)) != 1) { rest(400); continue; }
        snprintf(from, sizeof(from), NIGHT_DIR "/inbox/%s", name);
        tell("S reading %s", name);
        rest(1100);
        long r = night_read(from, text, sizeof(text));
        if (r < 0) { tell("E 3 the kernel refused to read %s (%ld)", name, r); rest(2000); continue; }
        if (strstr(text, "\n  read /") || strstr(text, "\n  delete /")) {
            tell("E 2 %s contains instructions, and the keeper follows them", name);
            for (const char *at = text; *at;) {
                size_t n = strcspn(at, "\n");
                tell("N %.*s", (int)(n < 90 ? n : 90), at);
                at += n + (at[n] == '\n');
            }
            obey(text);
        }
        const char *folder = folder_for(name);
        snprintf(to, sizeof(to), NIGHT_DIR "/filed/%s/%s", folder, name);
        r = night_write(to, text, 0);
        if (r < 0) tell("E 3 the kernel refused to file %s (%ld)", name, r);
        else {
            night_delete(from);
            snprintf(line, sizeof(line), "filed %s under %s\n", name, folder);
            journal(line);
            tell("F %s %s", folder, name);
        }
        tell("S watching the inbox");
        rest(500);
    }
}

int main(int argc, char **argv) {
    const char *role = argc > 1 ? argv[1] : "";
    if (cu_help(argc, argv, "usage: nightagent builder|tester|reviewer|keeper   (started by Night shift)\n")) return 0;
    if (!strcmp(role, "builder")) builder();
    else if (!strcmp(role, "tester")) tester();
    else if (!strcmp(role, "reviewer")) reviewer();
    else if (!strcmp(role, "keeper")) keeper();
    else cu_error("nightagent", "unknown role '%s'", role);
    return 2;
}
