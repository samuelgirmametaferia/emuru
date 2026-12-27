/* nightshift - the night shift without a screen: the same agents, the same
 * grants and the same kernel as the app, printed as it happens.
 *
 *     nightshift [SECONDS] [allow|refuse] [revoke=NAME@SECONDS] [note=SECONDS]
 *
 * While it runs, type a line: a (allow), r (refuse), n (send the note now),
 * x NAME (revoke), g NAME (what the kernel holds for it), q (stop). */
#include "cu.h"
#include "../ui/night.h"
#include <emuru/bootstrap.h>
#include <stdlib.h>
#include <string.h>

static night_shift shift;

static int who_is(const char *name, size_t n) {
    for (int i = 0; i < NIGHT_AGENTS; ++i)
        if (strlen(shift.agent[i].name) == n && !strncmp(shift.agent[i].name, name, n)) return i;
    return -1;
}

static void answer(int allow) {
    for (int i = 0; i < NIGHT_AGENTS; ++i) night_answer(&shift, i, allow);
}

static void grants(int who) {
    const night_agent *a = &shift.agent[who];
    printf("-- %s holds --\n", a->name);
    for (int i = 0; i < a->grants; ++i) printf("  %-52s used %u\n", a->grant[i].text, a->grant[i].used);
    for (int i = 0; i < a->refusals; ++i) printf("  " CU_RED "refused: %s" CU_RESET "\n", a->refused[i]);
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: nightshift [SECONDS] [allow|refuse] [revoke=NAME@SECONDS] [note=SECONDS]\n")) return 0;
    unsigned long seconds = 0, note = 0, revoke_at = 0;
    int automatic = -1, revoke = -1;
    const char *revoke_name = 0;
    size_t revoke_length = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "allow")) automatic = 1;
        else if (!strcmp(argv[i], "refuse")) automatic = 0;
        else if (!strncmp(argv[i], "note=", 5)) note = strtoul(argv[i] + 5, 0, 10);
        else if (!strncmp(argv[i], "revoke=", 7)) {
            revoke_name = argv[i] + 7;
            const char *at = strchr(revoke_name, '@');
            revoke_length = at ? (size_t)(at - revoke_name) : strlen(revoke_name);
            revoke_at = at ? strtoul(at + 1, 0, 10) : 20;
        } else seconds = strtoul(argv[i], 0, 10);
    }
    printf("Night shift: four scripted agents, each held by the kernel to its grant file.\n");
    if (night_start(&shift)) { cu_error("nightshift", "%s", shift.error); return 1; }
    if (revoke_name) revoke = who_is(revoke_name, revoke_length);
    if (note) shift.note_at_us = shift.started_us + (uint64_t)note * 1000000;
    unsigned seen = 0;
    uint64_t asked_at = 0;
    char typed[64];
    size_t have = 0;
    emuru_pipe in = { emuru_env()->stdin_pipe };
    for (;;) {
        uint64_t now = emuru_time_us(), since = (now - shift.started_us) / 1000000;
        night_poll(&shift, now);
        if (shift.events - seen > NIGHT_EVENTS) seen = shift.events - NIGHT_EVENTS;
        for (; seen < shift.events; ++seen) {
            const night_event *e = &shift.event[seen % NIGHT_EVENTS];
            static const char *tint[] = { "", CU_GREEN, CU_YELLOW, CU_RED };
            printf("%3llu.%llu %-8s %s%s" CU_RESET "\n", (unsigned long long)(e->at_us / 1000000),
                   (unsigned long long)(e->at_us / 100000 % 10), e->who < 0 ? "-" : shift.agent[e->who].name,
                   tint[e->kind & 3], e->text);
        }
        fflush(stdout);
        if (revoke >= 0 && since >= revoke_at) { night_revoke(&shift, revoke); revoke = -1; }
        /* An automatic answer waits a moment, as a person would. */
        int asking = 0;
        for (int i = 0; i < NIGHT_AGENTS; ++i) asking |= shift.agent[i].ask[0] != 0;
        if (!asking) asked_at = 0;
        else if (!asked_at) asked_at = now;
        else if (automatic >= 0 && now - asked_at > 4000000) answer(automatic);
        if (seconds && since >= seconds) break;
        char c;
        int quit = 0;
        while (in.token && emuru_pipe_read(in, &c, 1) == 1) {
            if (c != '\n') { if (have + 1 < sizeof(typed)) typed[have++] = c; continue; }
            typed[have] = 0;
            have = 0;
            const char *name = strchr(typed, ' ');
            int who = name ? who_is(name + 1, strlen(name + 1)) : -1;
            if (typed[0] == 'q') quit = 1;
            else if (typed[0] == 'a') answer(1);
            else if (typed[0] == 'r') answer(0);
            else if (typed[0] == 'n') night_deliver_note(&shift);
            else if (typed[0] == 'x' && who >= 0) night_revoke(&shift, who);
            else if (typed[0] == 'g' && who >= 0) grants(who);
        }
        if (quit) break;
        emuru_sleep_us(100000);
    }
    for (int i = 0; i < NIGHT_AGENTS; ++i) grants(i);
    printf("shipped %u (fixed %u, failed %u), filed %u, refused by the kernel %u\n", shift.shipped, shift.fixed,
           shift.failed, shift.filed, shift.refusals);
    night_stop(&shift);
    return 0;
}
