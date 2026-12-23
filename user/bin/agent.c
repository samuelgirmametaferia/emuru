/* agent - start, watch and stop programs that act for you.
 *
 * An agent file says what the agent may do, in the words the kernel enforces
 * (kernel/src/agent.rs), plus `name`, `program` and `args`. Anything it does
 * not say is refused. You remain the sponsor: nothing you could not do
 * yourself becomes possible, and `agent revoke` needs no password. */
#include "cu.h"
#include <emuru/ark.h>
#include <emuru/bootstrap.h>
#include <stdlib.h>
#include <string.h>

static const char usage[] =
    "usage: agent start FILE [ARG...]   create it from FILE and run its program\n"
    "       agent list                  every agent since boot, with its counters\n"
    "       agent show NAME             what it was granted\n"
    "       agent allow NAME            give it the one line it is asking for\n"
    "       agent refuse NAME           or do not\n"
    "       agent revoke NAME           stop its actuators, then its processes\n";

static char reply[8192];

static int fail(const char *what, long r) {
    size_t n = strlen(reply);
    while (n && reply[n - 1] == '\n') reply[--n] = 0;
    cu_error("agent", "%s: %s (%ld)", what, n ? reply : "refused", r);
    return 1;
}

/* The value of the first `key` line, copied to `out`. */
static int field(const char *text, const char *key, char *out, size_t size) {
    size_t k = strlen(key);
    for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : 0) {
        while (*line == ' ' || *line == '\t') ++line;
        if (strncmp(line, key, k) || (line[k] != ' ' && line[k] != '\t')) continue;
        line += k;
        while (*line == ' ' || *line == '\t') ++line;
        size_t n = strcspn(line, "\n#");
        while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) --n;
        if (n >= size) return 0;
        memcpy(out, line, n);
        out[n] = 0;
        return 1;
    }
    return 0;
}

static int has(const char *text, const char *verb) {
    size_t k = strlen(verb);
    for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : 0) {
        while (*line == ' ' || *line == '\t') ++line;
        if (!strncmp(line, verb, k) && (line[k] == ' ' || line[k] == '\t')) return 1;
    }
    return 0;
}

static int start(int argc, char **argv) {
    char path[CU_PATH], name[40], program[96], args[512] = "", token[33];
    if (cu_resolve(argv[0], path, sizeof(path))) { cu_error("agent", "%s: bad path", argv[0]); return 1; }
    char *text = cu_read_file(path, 0);
    if (!text) { cu_error("agent", "%s: %s", path, cu_reason()); return 1; }
    if (!field(text, "name", name, sizeof(name)) || !field(text, "program", program, sizeof(program))) {
        cu_error("agent", "%s: needs a name and a program", path);
        return 1;
    }
    field(text, "args", args, sizeof(args));
    for (int i = 1; i < argc; ++i) {
        if (args[0]) strncat(args, " ", sizeof(args) - strlen(args) - 1);
        cu_quote_append(args, sizeof(args), argv[i]);
    }
    /* A secret for programs that answer the network, passed out of sight of
     * the process list. */
    if (!getenv("AGENT_TOKEN")) {
        unsigned char raw[16];
        long r = emuru_random(raw, sizeof(raw));
        if (r < 0) { cu_error("agent", "no randomness (%ld)", r); return 1; }
        for (int i = 0; i < 16; ++i) snprintf(token + i * 2, 3, "%02x", raw[i]);
        emuru_setenv("AGENT_TOKEN", token);
    }

    long r = emuru_ark_simple(ARK_AGENT_CREATE, 0, name, text, reply, sizeof(reply));
    if (r < 0) return fail(name, r);
    /* The broker is always passed on: agents may only ask about themselves. */
    unsigned grants = EMURU_GRANT_ARK;
    if (has(text, "files")) grants |= EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE;
    if (has(text, "run")) grants |= EMURU_GRANT_LAUNCHER;
    if (has(text, "connect") || has(text, "listen")) grants |= EMURU_GRANT_NETWORK;
    if (has(text, "publish") || has(text, "subscribe")) grants |= EMURU_GRANT_TOPICS;
    r = emuru_ark_simple(ARK_AGENT_BIND, 0, name, "", reply, sizeof(reply));
    if (r < 0) return fail(name, r);
    emuru_process p;
    emuru_pipe none = { 0 };
    r = emuru_process_spawn(program, args, grants, none, &p);
    char ignored[64];
    emuru_ark_simple(ARK_AGENT_BIND, 0, "", "", ignored, sizeof(ignored));
    if (r < 0) {
        emuru_ark_simple(ARK_AGENT_REVOKE, 0, name, "", ignored, sizeof(ignored));
        cu_error("agent", "cannot run %s (%ld)", program, r);
        return 1;
    }
    char line[512];
    for (;;) {
        long n = emuru_pipe_read(p.output, line, sizeof(line));
        if (n > 0) { fwrite(line, 1, (size_t)n, stdout); fflush(stdout); continue; }
        if (n == EMURU_EAGAIN) { emuru_pipe_wait(p.output, 50000); continue; }
        break;
    }
    long status;
    while ((status = emuru_process_wait(p.pid)) == EMURU_EAGAIN) emuru_sleep_us(2000);
    emuru_process_reap(p.pid);
    /* The program is over; so is what it was allowed to do. */
    emuru_ark_simple(ARK_AGENT_REVOKE, 0, name, "", ignored, sizeof(ignored));
    return status < 0 ? 1 : (int)status;
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    const char *command = argc > 1 ? argv[1] : "list";
    if (!strcmp(command, "start") && argc > 2) return start(argc - 2, argv + 2);
    long r;
    if (!strcmp(command, "list")) {
        r = emuru_ark_simple(ARK_AGENT_LIST, 0, "", "", reply, sizeof(reply));
        if (r < 0) return fail("list", r);
        printf("%-12s %-8s %-10s %s\n", "AGENT", "STATE", "SPONSOR", "");
        for (char *line = strtok(reply, "\n"); line; line = strtok(0, "\n")) {
            char *f[4] = { line, "", "", "" };
            for (int i = 1; i < 4; ++i) {
                char *tab = strchr(f[i - 1], '\t');
                if (!tab) break;
                *tab = 0;
                f[i] = tab + 1;
            }
            printf("%-12s %-8s %-10s %s\n", f[0], f[1], f[2], f[3]);
        }
        return 0;
    }
    if (argc > 2 && !strcmp(command, "show")) {
        r = emuru_ark_simple(ARK_AGENT_SHOW, 0, argv[2], "", reply, sizeof(reply));
        if (r < 0) return fail(argv[2], r);
        fputs(reply, stdout);
        return 0;
    }
    if (argc > 2 && (!strcmp(command, "allow") || !strcmp(command, "refuse"))) {
        char grant[256], reason[256];
        r = emuru_ark_simple(ARK_AGENT_SHOW, 0, argv[2], "", reply, sizeof(reply));
        if (r < 0) return fail(argv[2], r);
        if (!field(reply, "asks=", grant, sizeof(grant))) { cu_error("agent", "%s is not asking for anything", argv[2]); return 1; }
        field(reply, "reason=", reason, sizeof(reason));
        r = emuru_ark_simple(ARK_AGENT_ANSWER, *command == 'a', argv[2], grant, reply, sizeof(reply));
        if (r < 0) return fail(argv[2], r);
        printf("%s: %s\n  %s\n  its reason: %s\n", argv[2], *command == 'a' ? "allowed" : "refused", grant, reason);
        return 0;
    }
    if (argc > 2 && !strcmp(command, "revoke")) {
        r = emuru_ark_simple(ARK_AGENT_REVOKE, 0, argv[2], "", reply, sizeof(reply));
        if (r < 0) return fail(argv[2], r);
        const char *stopped = strstr(reply, "actuators_stopped="), *ns = strstr(reply, "nanoseconds=");
        printf("%s: revoked. %ld actuator%s stopped in %.1f us\n", argv[2], stopped ? atol(stopped + 18) : 0,
               stopped && atol(stopped + 18) == 1 ? "" : "s", ns ? (double)atol(ns + 12) / 1000.0 : 0.0);
        return 0;
    }
    fputs(usage, stderr);
    return 2;
}
