#ifndef EMURU_ARK_H
#define EMURU_ARK_H
/* The ark authority broker (docs/ark.md).
 *
 * Every request names one operation; the broker evaluates it against the
 * caller's session principal (human, agent or system) and explicit policies.
 * There is no superuser: the owner too must elevate, and guards can bind them.
 * Replies are text, one `key=value` or tab-separated record per line, so
 * agents can parse them without screen scraping. */
#include <stddef.h>
#include <stdint.h>

enum {
    ARK_WHOAMI = 1,       /*                                  -> session=…            */
    ARK_SETUP = 2,        /* a=name b=password (first boot)                          */
    ARK_LOGIN = 3,        /* a=name b=password                                       */
    ARK_ELEVATE = 4,      /* b=password arg=seconds (0 = 300, max 1800)              */
    ARK_DROP = 5,
    ARK_USER_ADD = 6,     /* a=name b=password (owner, elevated)                     */
    ARK_USER_DEL = 7,     /* a=name                                                  */
    ARK_USER_LIST = 8,
    ARK_PASSWD = 9,       /* a=name ("" = self) b=old c=new                          */
    ARK_GUARD_SET = 10,   /* a=path b="ops=…;rule=any|all|N;with=a,b!"              */
    ARK_GUARD_CLEAR = 11, /* a=path                                                  */
    ARK_GUARD_LIST = 12,
    ARK_GUARD_CHECK = 13, /* a=path b=ops                                            */
    ARK_TERMINATE = 14,   /* arg=pid                                                 */
    ARK_INSPECT_PROCESS = 15, /* arg=pid                                             */
    ARK_PROCESSES = 16,
    ARK_AUDIT = 17,       /* arg=records (1..200)                                    */
    ARK_AUTOLOGIN = 18,   /* system only: next spawns run as the owner               */
    ARK_INSPECT = 19,     /* a=topic                                                 */
    ARK_POWER = 20,       /* arg: 1 power off, 2 reboot                              */
    ARK_USER_FLAGS = 21,  /* a=name arg: 1 autologin on, 2 off                       */
    ARK_FS_STATS = 22,    /* volume statistics (key=value)                           */
    ARK_FS_CHECK = 23,    /* fsck: verify every block (owner)                        */
    ARK_FS_DEFRAG = 24,   /* arg 1 = dry run (owner); else rewrite (owner, elevated) */
    ARK_AGENT_CREATE = 25, /* a=name b=grant text                                    */
    ARK_AGENT_BIND = 26,   /* a=name: our next children act as it; "" ends that      */
    ARK_AGENT_REVOKE = 27, /* a=name; its actuators hold and its processes end       */
    ARK_AGENT_LIST = 28,
    ARK_AGENT_SHOW = 29,   /* a=name (an agent asks about itself)                    */
    ARK_AGENT_ASK = 30,    /* agents only. arg 0: a=one grant line b=reason; arg 1: look.
                            * Replies "waiting", "allowed", "refused" or "none"      */
    ARK_AGENT_ANSWER = 31, /* sponsor: a=name b=the line shown, arg 1 allow, 0 refuse */
};

/* Returns 0 or a negative error (-13 denied, -22 invalid, -2 unknown, -17
 * exists, -11 try again); `reply` receives the broker's explanation either way. */
long emuru_ark_call(unsigned op, uint64_t arg, const char *a, const void *b, size_t b_len,
                    const char *c, char *reply, size_t capacity);

static inline long emuru_ark_simple(unsigned op, uint64_t arg, const char *a, const char *b,
                                    char *reply, size_t capacity) {
    size_t bl = 0;
    if (b) while (b[bl]) ++bl;
    return emuru_ark_call(op, arg, a, b, bl, 0, reply, capacity);
}
#endif
