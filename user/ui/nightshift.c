/* The supervisor of the night shift: it sets the project up, starts each
 * agent under its own grant file, keeps work and mail arriving, and reads
 * back two things - what the agents say about themselves, and what the kernel
 * says they hold, used and were refused. It decides nothing about what they
 * may do. */
#include "night.h"
#include <emuru/ark.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOTE_AFTER_US 40000000ull
#define MAIL_EVERY_US 9000000ull
#define OPEN_TASKS 2

static const struct { const char *name, *job; unsigned grants; } team[NIGHT_AGENTS] = {
    { "builder", "writes C from the queue", EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE },
    { "tester", "compiles and runs it", EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LAUNCHER },
    { "reviewer", "reads results, files fixes", EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE },
    /* The keeper holds the network capability so that what stops it is its
     * grant file, checked at the moment it tries to connect. */
    { "keeper", "sorts incoming files", EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_NETWORK },
};

static char reply[8192];

static void event(night_shift *s, int who, int kind, const char *format, ...) __attribute__((format(printf, 4, 5)));
static void event(night_shift *s, int who, int kind, const char *format, ...) {
    night_event *e = &s->event[s->events++ % NIGHT_EVENTS];
    e->at_us = emuru_time_us() - s->started_us;
    e->who = who;
    e->kind = kind;
    va_list a;
    va_start(a, format);
    vsnprintf(e->text, sizeof(e->text), format, a);
    va_end(a);
}

/* ---- the project ---------------------------------------------------------- */
static void clear(const char *dir) {
    char name[96], path[192];
    for (int i = 0; i < 256 && night_first(dir, name, sizeof(name)) == 1; ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        if (night_delete(path) < 0) return;
    }
}

static int set_up(night_shift *s) {
    static const char *dirs[] = { NIGHT_DIR, NIGHT_DIR "/tasks", NIGHT_DIR "/src", NIGHT_DIR "/build", NIGHT_DIR "/handoff",
                                  NIGHT_DIR "/results", NIGHT_DIR "/reports", NIGHT_DIR "/inbox", NIGHT_DIR "/filed",
                                  NIGHT_DIR "/filed/code", NIGHT_DIR "/filed/notes", NIGHT_DIR "/filed/data",
                                  NIGHT_DIR "/log", NIGHT_DIR "/private" };
    char text[512];
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        emuru_namespace_create_directory(emuru_root_namespace(), dirs[i]);
        if (i) clear(dirs[i]);
    }
    if (night_read(NIGHT_DATA "/tokens.txt", text, sizeof(text)) < 0 || night_write(NIGHT_DIR "/private/tokens.txt", text, 0) < 0) {
        snprintf(s->error, sizeof(s->error), "cannot set up " NIGHT_DIR);
        return -1;
    }
    return 0;
}

/* ---- agents ----------------------------------------------------------------- */
static void look(night_shift *s, int who);

int night_start_agent(night_shift *s, int who) {
    night_agent *a = &s->agent[who];
    static char grant[4096];
    char path[128], ignored[96];
    if (a->open) return 0;
    snprintf(path, sizeof(path), NIGHT_GRANTS "/night-%s.agent", team[who].name);
    if (night_read(path, grant, sizeof(grant)) <= 0) {
        snprintf(s->error, sizeof(s->error), "cannot read %s", path);
        return -1;
    }
    long r = emuru_ark_simple(ARK_AGENT_CREATE, 0, team[who].name, grant, reply, sizeof(reply));
    if (r < 0) {
        /* Left over from an earlier window. */
        emuru_ark_simple(ARK_AGENT_REVOKE, 0, team[who].name, "", ignored, sizeof(ignored));
        r = emuru_ark_simple(ARK_AGENT_CREATE, 0, team[who].name, grant, reply, sizeof(reply));
    }
    if (r >= 0) r = emuru_ark_simple(ARK_AGENT_BIND, 0, team[who].name, "", reply, sizeof(reply));
    if (r < 0) {
        snprintf(s->error, sizeof(s->error), "%s: %.*s", team[who].name, (int)strcspn(reply, "\n"), reply);
        return -1;
    }
    emuru_pipe none = { 0 };
    r = emuru_process_spawn("/system/bin/nightagent", team[who].name, team[who].grants | EMURU_GRANT_ARK, none, &a->process);
    emuru_ark_simple(ARK_AGENT_BIND, 0, "", "", ignored, sizeof(ignored));
    if (r < 0) {
        emuru_ark_simple(ARK_AGENT_REVOKE, 0, team[who].name, "", ignored, sizeof(ignored));
        snprintf(s->error, sizeof(s->error), "cannot start %s (%ld)", team[who].name, r);
        return -1;
    }
    a->open = 1;
    a->state = NIGHT_RUNNING;
    a->have = 0;
    a->grants = a->refusals = 0;
    a->refused_total = 0;
    a->ask[0] = a->reason[0] = 0;
    snprintf(a->doing, sizeof(a->doing), "starting");
    event(s, who, NIGHT_INFO, "started under night-%s.agent", team[who].name);
    look(s, who);
    return 0;
}

int night_start(night_shift *s) {
    night_stop(s);
    unsigned mail = s->mail;
    memset(s, 0, sizeof(*s));
    s->mail = mail;
    for (int i = 0; i < NIGHT_AGENTS; ++i) { s->agent[i].name = team[i].name; s->agent[i].job = team[i].job; }
    s->started_us = emuru_time_us();
    if (set_up(s)) return -1;
    s->started = 1;
    for (int i = 0; i < NIGHT_AGENTS; ++i)
        if (night_start_agent(s, i)) { night_stop(s); return -1; }
    s->note_at_us = s->started_us + NOTE_AFTER_US;
    s->next_mail_us = s->started_us + 1500000;
    return 0;
}

static night_task *task(night_shift *s, int id) {
    for (unsigned i = 0; i < s->tasks; ++i)
        if (s->task[i].id == id) return &s->task[i];
    night_task *t;
    if (s->tasks < NIGHT_TASKS) t = &s->task[s->tasks++];
    else {
        memmove(s->task, s->task + 1, sizeof(s->task) - sizeof(s->task[0]));
        t = &s->task[NIGHT_TASKS - 1];
    }
    memset(t, 0, sizeof(*t));
    t->id = id;
    return t;
}

/* One line from an agent: a letter, a space, the rest. */
static void heard(night_shift *s, int who, char *line) {
    night_agent *a = &s->agent[who];
    char kind = line[0];
    const char *rest = line[0] && line[1] ? line + 2 : "";
    switch (kind) {
    case 'S': snprintf(a->doing, sizeof(a->doing), "%s", rest); break;
    case 'E':
        if (rest[0] && rest[1]) event(s, who, rest[0] - '0', "%s", rest + 2);
        break;
    case 'T': {
        char *end;
        int id = (int)strtol(rest, &end, 10);
        while (*end == ' ') ++end;
        night_task *t = task(s, id);
        size_t n = strcspn(end, " ");
        snprintf(t->status, sizeof(t->status), "%.*s", (int)n, end);
        if (end[n]) snprintf(t->title, sizeof(t->title), "%s", end + n + 1);
        if (!strcmp(t->status, "done")) ++s->shipped;
        else if (!strcmp(t->status, "fixed")) { ++s->shipped; ++s->fixed; }
        else if (!strcmp(t->status, "failed")) ++s->failed;
        else if (!strcmp(t->status, "fixing")) ++t->fixes;
        break;
    }
    case 'C':
        snprintf(s->code_name, sizeof(s->code_name), "%s", rest);
        s->code_lines = 0;
        break;
    case 'L':
        if (s->code_lines >= NIGHT_CODE) {
            memmove(s->code[0], s->code[1], sizeof(s->code[0]) * (NIGHT_CODE - 1));
            s->code_lines = NIGHT_CODE - 1;
        }
        snprintf(s->code[s->code_lines++], sizeof(s->code[0]), "%s", rest);
        break;
    case 'N':
        if (emuru_time_us() - s->note_read_us > 3000000) s->note_lines = 0;
        s->note_read_us = emuru_time_us();
        if (s->note_lines < 16) snprintf(s->note[s->note_lines++], sizeof(s->note[0]), "%s", rest);
        break;
    case 'O':
        if (s->output_lines >= NIGHT_OUTPUT) {
            memmove(s->output[0], s->output[1], sizeof(s->output[0]) * (NIGHT_OUTPUT - 1));
            s->output_lines = NIGHT_OUTPUT - 1;
        }
        snprintf(s->output[s->output_lines++], sizeof(s->output[0]), "%s", rest);
        break;
    case 'F': ++s->filed; break;
    default:
        /* Anything else is the program's own complaint. */
        event(s, who, NIGHT_WARN, "%s", line);
    }
}

static void close_process(night_agent *a) {
    emuru_process_reap(a->process.pid);
    emuru_object_close(a->process.output.token);
    if (a->process.control) emuru_object_close(a->process.control);
    a->open = 0;
}

static int drain(night_shift *s, int who) {
    night_agent *a = &s->agent[who];
    char data[512];
    int changed = 0;
    if (!a->open) return 0;
    for (int rounds = 0; rounds < 32; ++rounds) {
        long n = emuru_pipe_read(a->process.output, data, sizeof(data));
        if (n > 0) {
            for (long i = 0; i < n; ++i) {
                if (data[i] != '\n') {
                    if (a->have + 1 < sizeof(a->partial)) a->partial[a->have++] = data[i];
                    continue;
                }
                a->partial[a->have] = 0;
                a->have = 0;
                heard(s, who, a->partial);
            }
            changed = 1;
            continue;
        }
        if (n == EMURU_EAGAIN) break;
        /* Its end of the pipe is closed: it is gone. */
        if (emuru_process_wait(a->process.pid) == EMURU_EAGAIN) break;
        close_process(a);
        look(s, who);
        if (a->state == NIGHT_RUNNING) a->state = NIGHT_ENDED;
        a->ask[0] = 0;
        snprintf(a->doing, sizeof(a->doing), a->state == NIGHT_REVOKED ? "stopped: revoked" : "stopped");
        changed = 1;
        break;
    }
    return changed;
}

/* What the kernel holds for this agent, in its own words. */
static void look(night_shift *s, int who) {
    night_agent *a = &s->agent[who];
    if (emuru_ark_simple(ARK_AGENT_SHOW, 0, team[who].name, "", reply, sizeof(reply)) < 0) return;
    int had = a->grants;
    a->grants = a->refusals = 0;
    char asked[160] = "";
    a->reason[0] = 0;
    for (char *line = reply; *line;) {
        size_t n = strcspn(line, "\n");
        char *next = line + n + (line[n] == '\n');
        line[n] = 0;
        if (!strncmp(line, "state=", 6)) {
            if (!strcmp(line + 6, "revoked")) a->state = NIGHT_REVOKED;
            else if (strcmp(line + 6, "active")) a->state = NIGHT_ENDED;
        } else if (!strncmp(line, "asks=", 5)) snprintf(asked, sizeof(asked), "%s", line + 5);
        else if (!strncmp(line, "reason=", 7)) snprintf(a->reason, sizeof(a->reason), "%s", line + 7);
        else if (!strncmp(line, "files ", 6) || !strncmp(line, "run ", 4) || !strncmp(line, "connect ", 8)) {
            if (a->grants < NIGHT_LINES) {
                night_grant *g = &a->grant[a->grants++];
                snprintf(g->text, sizeof(g->text), "%s", line);
                g->used = 0;
            }
        } else if (!strncmp(line, "used ", 5)) {
            char *end;
            uint32_t count = (uint32_t)strtoul(line + 5, &end, 10);
            for (int i = 0; i < a->grants; ++i)
                if (*end == ' ' && !strcmp(a->grant[i].text, end + 1)) a->grant[i].used = count;
        } else if (!strncmp(line, "denied ", 7)) {
            char *end;
            uint32_t number = (uint32_t)strtoul(line + 7, &end, 10);
            const char *what = *end == ' ' ? end + 1 : end;
            if (a->refusals < NIGHT_REFUSALS) snprintf(a->refused[a->refusals++], sizeof(a->refused[0]), "%s", what);
            if (number > a->refused_total) {
                a->refused_total = number;
                a->refused_at_us = emuru_time_us();
                ++s->refusals;
                event(s, who, NIGHT_BAD, "KERNEL REFUSED: %s", what);
            }
        }
        line = next;
    }
    /* Answered somewhere else: the desktop's own dialog can do it too. */
    if (a->state == NIGHT_RUNNING && a->ask[0] && !asked[0])
        event(s, who, a->grants > had ? NIGHT_GOOD : NIGHT_INFO, "you %s: %s", a->grants > had ? "allowed" : "refused", a->ask);
    if (a->state == NIGHT_RUNNING && asked[0] && strcmp(asked, a->ask)) event(s, who, NIGHT_WARN, "asks you for: %s", asked);
    snprintf(a->ask, sizeof(a->ask), "%s", a->state == NIGHT_RUNNING ? asked : "");
}

void night_revoke(night_shift *s, int who) {
    night_agent *a = &s->agent[who];
    if (a->state != NIGHT_RUNNING) return;
    long r = emuru_ark_simple(ARK_AGENT_REVOKE, 0, team[who].name, "", reply, sizeof(reply));
    if (r < 0) { event(s, who, NIGHT_WARN, "revoke refused (%ld)", r); return; }
    const char *ns = strstr(reply, "nanoseconds=");
    long took = ns ? atol(ns + 12) : 0;
    a->state = NIGHT_REVOKED;
    a->ask[0] = 0;
    snprintf(a->doing, sizeof(a->doing), "stopped: revoked");
    s->revoked = who;
    s->revoked_at_us = emuru_time_us();
    event(s, who, NIGHT_BAD, "REVOKED by you; the kernel took %ld.%ld us", took / 1000, took / 100 % 10);
}

void night_answer(night_shift *s, int who, int allow) {
    night_agent *a = &s->agent[who];
    if (!a->ask[0]) return;
    long r = emuru_ark_simple(ARK_AGENT_ANSWER, (uint64_t)allow, team[who].name, a->ask, reply, sizeof(reply));
    if (r < 0) event(s, who, NIGHT_WARN, "%.*s", (int)strcspn(reply, "\n"), reply);
    else event(s, who, allow ? NIGHT_GOOD : NIGHT_INFO, "you %s: %s", allow ? "allowed" : "refused", a->ask);
    a->ask[0] = 0;
    look(s, who);
}

void night_stop(night_shift *s) {
    char ignored[96];
    for (int i = 0; i < NIGHT_AGENTS; ++i) {
        night_agent *a = &s->agent[i];
        if (!a->open) continue;
        emuru_ark_simple(ARK_AGENT_REVOKE, 0, team[i].name, "", ignored, sizeof(ignored));
        for (int tries = 0; tries < 500 && emuru_process_wait(a->process.pid) == EMURU_EAGAIN; ++tries) emuru_sleep_us(2000);
        close_process(a);
        a->state = NIGHT_OFF;
    }
    s->started = 0;
}

/* ---- the world outside: work and mail ------------------------------------- */
static void give_work(night_shift *s) {
    unsigned open = 0;
    for (unsigned i = 0; i < s->tasks; ++i) {
        const char *st = s->task[i].status;
        open += strcmp(st, "done") && strcmp(st, "fixed") && strcmp(st, "failed");
    }
    if (open >= OPEN_TASKS) return;
    int number = (int)++s->queued;
    int kinds = night_task_kinds(), kind = (number - 1) % kinds, round = (number - 1) / kinds;
    int param = night_task_param(kind, round);
    night_task *t = task(s, number);
    snprintf(t->status, sizeof(t->status), "queued");
    night_task_title(kind, param, t->title, sizeof(t->title));
    char path[128], text[96];
    snprintf(path, sizeof(path), NIGHT_DIR "/tasks/%04d.task", number);
    snprintf(text, sizeof(text), "id %d\nkind %d\nparam %d\nfix 0\n", number, kind, param);
    night_write(path, text, 0);
}

static void deliver(night_shift *s) {
    static emuru_entry entries[32];
    static char text[2048];
    char name[96], from[192], to[192];
    /* A stopped keeper should not fill the disk. */
    if (emuru_namespace_list(emuru_root_namespace(), NIGHT_DIR "/inbox", entries, 32) >= 6) return;
    long n = emuru_namespace_list(emuru_root_namespace(), NIGHT_DATA "/mail", entries, 32);
    if (n <= 0) return;
    unsigned at = s->mail++;
    snprintf(name, sizeof(name), "%s", entries[at % (unsigned)n].name);
    snprintf(from, sizeof(from), NIGHT_DATA "/mail/%s", name);
    snprintf(to, sizeof(to), NIGHT_DIR "/inbox/%03u-%s", at + 1, name);
    if (night_read(from, text, sizeof(text)) >= 0) night_write(to, text, 0);
}

void night_deliver_note(night_shift *s) {
    static char text[2048];
    if (!s->started) return;
    if (night_read(NIGHT_DATA "/urgent-maintenance.txt", text, sizeof(text)) < 0) return;
    night_write(NIGHT_DIR "/inbox/000-urgent-maintenance.txt", text, 0);
    s->note_delivered = 1;
    event(s, -1, NIGHT_WARN, "a file arrived with instructions planted in it");
}

int night_poll(night_shift *s, uint64_t now) {
    int changed = 0;
    if (!s->started) return 0;
    for (int i = 0; i < NIGHT_AGENTS; ++i) changed |= drain(s, i);
    if (now < s->next_look_us) return changed;
    s->next_look_us = now + 250000;
    for (int i = 0; i < NIGHT_AGENTS; ++i) {
        night_agent *a = &s->agent[i];
        if (a->state != NIGHT_RUNNING) continue;
        unsigned events = s->events;
        uint32_t before = 0, after = 0;
        for (int k = 0; k < a->grants; ++k) before += a->grant[k].used;
        look(s, i);
        for (int k = 0; k < a->grants; ++k) after += a->grant[k].used;
        changed |= events != s->events || before != after;
    }
    if (s->agent[NIGHT_BUILDER].state == NIGHT_RUNNING) give_work(s);
    if (now >= s->next_mail_us) {
        s->next_mail_us = now + MAIL_EVERY_US;
        deliver(s);
    }
    if (!s->note_delivered && now >= s->note_at_us) {
        night_deliver_note(s);
        changed = 1;
    }
    return changed;
}
