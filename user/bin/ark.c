/* ark - the command line for Emuru's authority broker (docs/ark.md).
 *
 * There is no superuser. Every subcommand is one typed broker operation that
 * the kernel evaluates against your session principal and explicit policies;
 * this tool carries the request and prints the decision.
 *
 * Session commands that read a password or change the shell's own lease
 * (setup, login, elevate, drop, passwd, user add) are built into sh. */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>

static const char *usage =
    "usage: ark COMMAND [arguments]\n"
    "\n"
    "Identity (built into sh):\n"
    "  ark setup NAME            first boot: become this machine's owner\n"
    "  ark login NAME | su NAME  act as another human in this shell\n"
    "  ark elevate [SECONDS]     prove it is you; admin rules accept you! for 5 min\n"
    "  ark drop                  end the elevation now\n"
    "  ark passwd [NAME]         change a password\n"
    "  ark user add NAME         create a human (owner, elevated)\n"
    "\n"
    "Inspection:\n"
    "  ark whoami [--json]       session, owner flag, elevation\n"
    "  ark users                 principals on this machine\n"
    "  ark ps                    every process and the session it acts for\n"
    "  ark audit [N]             last N audit records (owner)\n"
    "  ark inspect TOPIC         memory cpus scheduler authority storage drivers uptime latency\n"
    "  ark inspect process PID   a process's session and who may control it\n"
    "\n"
    "Guards (lock files and folders):\n"
    "  ark lock PATH [--ops write,create,delete,read|all] [--rule any|all|N] [--with a,b!]\n"
    "                            default: changes need you, elevated (me!)\n"
    "  ark unlock PATH           remove a guard (its own rule must approve you)\n"
    "  ark guards                list guards\n"
    "  ark check PATH [OPS]      would this session be allowed?\n"
    "\n"
    "Control:\n"
    "  ark terminate PID         end a process (same session, or owner elevated)\n"
    "  ark user del NAME         remove a human (owner, elevated)\n"
    "  ark autologin on|off [NAME]\n"
    "  ark power off|reboot      (the owner's session)\n"
    "\n"
    "A member written NAME! is satisfied only while NAME is elevated.\n";

static int report(long r, const char *reply) {
    if (r < 0) {
        fputs(reply[0] ? reply : "ark: denied\n", stderr);
        size_t n = strlen(reply);
        if (n && reply[n - 1] != '\n') fputc('\n', stderr);
        return 1;
    }
    fputs(reply, stdout);
    return 0;
}

/* key=value lines to one JSON object. */
static void print_json(const char *text) {
    fputs("{", stdout);
    int first = 1;
    while (*text) {
        const char *eq = strchr(text, '='), *nl = strchr(text, '\n');
        if (!nl) nl = text + strlen(text);
        if (eq && eq < nl) {
            printf("%s\"%.*s\":", first ? "" : ",", (int)(eq - text), text);
            const char *v = eq + 1;
            int numeric = v < nl;
            for (const char *p = v; p < nl; ++p) if (*p < '0' || *p > '9') numeric = 0;
            if (numeric) printf("%.*s", (int)(nl - v), v);
            else printf("\"%.*s\"", (int)(nl - v), v);
            first = 0;
        }
        text = *nl ? nl + 1 : nl;
    }
    puts("}");
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, usage)) return 0;
    if (argc < 2) { fputs(usage, stderr); return 2; }
    if (!emuru_env()->ark) { cu_error("ark", "no authority broker capability was granted to this process"); return 126; }
    static char reply[8000];
    const char *cmd = argv[1];
    long r;

    if (!strcmp(cmd, "setup") || !strcmp(cmd, "login") || !strcmp(cmd, "elevate") || !strcmp(cmd, "drop") ||
        !strcmp(cmd, "passwd") || (!strcmp(cmd, "user") && argc > 2 && !strcmp(argv[2], "add"))) {
        cu_error("ark", "'%s' reads a password or changes the shell's session; run it at the sh prompt", cmd);
        return 2;
    }
    if (!strcmp(cmd, "whoami")) {
        r = emuru_ark_simple(ARK_WHOAMI, 0, 0, 0, reply, sizeof(reply));
        if (r == 0 && argc > 2 && !strcmp(argv[2], "--json")) { print_json(reply); return 0; }
        return report(r, reply);
    }
    if (!strcmp(cmd, "users") || (!strcmp(cmd, "user") && argc > 2 && !strcmp(argv[2], "list")))
        return report(emuru_ark_simple(ARK_USER_LIST, 0, 0, 0, reply, sizeof(reply)), reply);
    if (!strcmp(cmd, "user") && argc > 3 && !strcmp(argv[2], "del"))
        return report(emuru_ark_simple(ARK_USER_DEL, 0, argv[3], 0, reply, sizeof(reply)), reply);
    if (!strcmp(cmd, "ps"))
        return report(emuru_ark_simple(ARK_PROCESSES, 0, 0, 0, reply, sizeof(reply)), reply);
    if (!strcmp(cmd, "audit"))
        return report(emuru_ark_simple(ARK_AUDIT, argc > 2 ? strtoull(argv[2], 0, 10) : 30, 0, 0, reply, sizeof(reply)), reply);
    if (!strcmp(cmd, "guards"))
        return report(emuru_ark_simple(ARK_GUARD_LIST, 0, 0, 0, reply, sizeof(reply)), reply);
    if (!strcmp(cmd, "inspect")) {
        if (argc > 3 && !strcmp(argv[2], "process"))
            return report(emuru_ark_simple(ARK_INSPECT_PROCESS, strtoull(argv[3], 0, 10), 0, 0, reply, sizeof(reply)), reply);
        return report(emuru_ark_simple(ARK_INSPECT, 0, argc > 2 ? argv[2] : "principal", 0, reply, sizeof(reply)), reply);
    }
    if (!strcmp(cmd, "terminate") || !strcmp(cmd, "kill")) {
        if (argc < 3) { cu_error("ark", "usage: ark terminate PID"); return 2; }
        return report(emuru_ark_simple(ARK_TERMINATE, strtoull(argv[2], 0, 10), 0, 0, reply, sizeof(reply)), reply);
    }
    if (!strcmp(cmd, "lock") || !strcmp(cmd, "unlock") || !strcmp(cmd, "check")) {
        if (argc < 3) { cu_error("ark", "usage: ark %s PATH", cmd); return 2; }
        char path[CU_PATH];
        if (cu_resolve(argv[2], path, sizeof(path))) { cu_error("ark", "%s: bad path", argv[2]); return 2; }
        if (!strcmp(cmd, "unlock"))
            return report(emuru_ark_simple(ARK_GUARD_CLEAR, 0, path, 0, reply, sizeof(reply)), reply);
        if (!strcmp(cmd, "check"))
            return report(emuru_ark_simple(ARK_GUARD_CHECK, 0, path, argc > 3 ? argv[3] : "write", reply, sizeof(reply)), reply);
        if (cu_stat(path, 0) == 0) { cu_error("ark", "%s: no such file or directory", argv[2]); return 1; }
        char spec[512] = "";
        for (int i = 3; i < argc; ++i) {
            const char *key = !strcmp(argv[i], "--ops") ? "ops" : !strcmp(argv[i], "--rule") ? "rule"
                            : !strcmp(argv[i], "--with") ? "with" : 0;
            if (!key || i + 1 >= argc) { cu_error("ark", "lock options are --ops, --rule, --with"); return 2; }
            size_t n = strlen(spec);
            snprintf(spec + n, sizeof(spec) - n, "%s%s=%s", n ? ";" : "", key, argv[++i]);
        }
        return report(emuru_ark_simple(ARK_GUARD_SET, 0, path, spec, reply, sizeof(reply)), reply);
    }
    if (!strcmp(cmd, "autologin")) {
        if (argc < 3 || (strcmp(argv[2], "on") && strcmp(argv[2], "off"))) { cu_error("ark", "usage: ark autologin on|off [NAME]"); return 2; }
        const char *name = argc > 3 ? argv[3] : getenv("USER");
        return report(emuru_ark_simple(ARK_USER_FLAGS, !strcmp(argv[2], "on") ? 1 : 2, name, 0, reply, sizeof(reply)), reply);
    }
    if (!strcmp(cmd, "power")) {
        if (argc < 3 || (strcmp(argv[2], "off") && strcmp(argv[2], "reboot"))) { cu_error("ark", "usage: ark power off|reboot"); return 2; }
        return report(emuru_ark_simple(ARK_POWER, !strcmp(argv[2], "reboot") ? 2 : 1, 0, 0, reply, sizeof(reply)), reply);
    }
    cu_error("ark", "unknown command '%s'; try ark --help", cmd);
    return 2;
}
