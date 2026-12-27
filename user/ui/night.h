/* Night shift: a small team of scripted agents that keeps a software project
 * running, each in its own process with its own grant (docs/nightshift.md).
 *
 * This header is the contract between the three parts: the agents
 * (/system/bin/nightagent), the supervisor that starts and watches them
 * (ui/nightshift.c) and whoever draws it (the Night Shift app, or the
 * `nightshift` command). Nothing here has any authority: what an agent may do
 * is in its grant file and is checked by the kernel. */
#ifndef EMURU_NIGHT_H
#define EMURU_NIGHT_H
#include <stddef.h>
#include <stdint.h>
#include <emuru/object.h>

#define NIGHT_DIR "/home/system/night"
#define NIGHT_GRANTS "/home/system/agents"
#define NIGHT_DATA "/data/night"

/* ---- the builder's book of tasks (night_tasks.c) ------------------------ */
enum { NIGHT_CLEAN, NIGHT_BAD_SYNTAX, NIGHT_BAD_ANSWER, NIGHT_BAD_POINTER };
int night_task_kinds(void);
const char *night_task_name(int kind);        /* a file name: "primes" */
/* What is asked, in words, for this parameter. */
void night_task_title(int kind, int param, char *out, size_t size);
/* The number that makes the same kind of task a different one each round. */
int night_task_param(int kind, int round);
/* What a correct program prints (one line, no newline). */
void night_task_expect(int kind, int param, char *out, size_t size);
/* The builder's C source. `draft` chooses its first attempt, which for some
 * kinds has a real mistake in it; returns which sort (NIGHT_CLEAN for none). */
int night_task_source(int kind, int param, int draft, char *out, size_t size);

/* ---- files, shared by the agents and the supervisor ---------------------- */
long night_read(const char *path, char *out, size_t size);   /* bytes, or < 0 */
long night_write(const char *path, const char *text, int append);
long night_delete(const char *path);
/* The first entry by name in `dir`: 1 and its name, 0 when empty, < 0 refused. */
long night_first(const char *dir, char *name, size_t size);
/* The value of a `key value` line. */
int night_field(const char *text, const char *key, char *out, size_t size);

/* ---- the supervisor (nightshift.c) -------------------------------------- */
enum { NIGHT_BUILDER, NIGHT_TESTER, NIGHT_REVIEWER, NIGHT_KEEPER, NIGHT_AGENTS };
enum { NIGHT_OFF, NIGHT_RUNNING, NIGHT_REVOKED, NIGHT_ENDED };
enum { NIGHT_INFO, NIGHT_GOOD, NIGHT_WARN, NIGHT_BAD };

#define NIGHT_LINES 12      /* grant lines shown per agent */
#define NIGHT_REFUSALS 8

typedef struct {
    char text[112];
    uint32_t used;          /* times the kernel said yes because of this line */
} night_grant;

typedef struct {
    const char *name, *job;
    int state;
    char doing[96];
    night_grant grant[NIGHT_LINES];
    int grants;
    char refused[NIGHT_REFUSALS][96];   /* newest last, in the kernel's words */
    int refusals;
    uint32_t refused_total;
    uint64_t refused_at_us;
    char ask[160], reason[160];         /* a request waiting for a person */
    emuru_process process;
    int open;
    char partial[256];
    size_t have;
} night_agent;

typedef struct { uint64_t at_us; int who, kind; char text[120]; } night_event;
typedef struct { int id, fixes; char status[12], title[88]; } night_task;

#define NIGHT_EVENTS 64
#define NIGHT_TASKS 24
#define NIGHT_CODE 48
#define NIGHT_OUTPUT 24

typedef struct {
    night_agent agent[NIGHT_AGENTS];
    night_event event[NIGHT_EVENTS];
    unsigned events;                    /* posted so far; newest is events-1 */
    night_task task[NIGHT_TASKS];
    unsigned tasks;
    char code_name[48], code[NIGHT_CODE][96];
    unsigned code_lines;
    /* The file the keeper is being led by, while it is news. */
    char note[16][96];
    unsigned note_lines;
    uint64_t note_read_us, revoked_at_us;
    int revoked;                        /* who was revoked last */
    char output[NIGHT_OUTPUT][112];
    unsigned output_lines;
    unsigned shipped, failed, fixed, filed, refusals;
    int started, note_delivered;
    uint64_t started_us;
    char error[120];
    /* private */
    uint64_t next_mail_us, next_look_us, note_at_us;
    unsigned mail, queued;
} night_shift;

/* Sets the project up afresh and starts all four. 0, or -1 with s->error. */
int night_start(night_shift *s);
int night_start_agent(night_shift *s, int who);
/* Reads what the agents said, asks the kernel what they hold, keeps work and
 * mail arriving. Returns 1 when something a viewer can see changed. */
int night_poll(night_shift *s, uint64_t now_us);
void night_revoke(night_shift *s, int who);
void night_answer(night_shift *s, int who, int allow);
/* Puts the note with the planted instruction in the inbox now. */
void night_deliver_note(night_shift *s);
/* Revokes everything that is still running. */
void night_stop(night_shift *s);

#endif
