/* init - the first process on a machine with a graphics backend.
 *
 * It holds the root of authority (files, launcher, GPU, input, ark) and does
 * four jobs:
 *   1. start the chosen desktop (a "rice") and delegate it exactly the
 *      capabilities a desktop needs;
 *   2. restart it when it dies, falling back to another rice if one keeps
 *      crashing;
 *   3. perform rice switches: a desktop (or Settings, or `echo windows >
 *      ~/.rice` in a shell) only writes its request to /home/system/.rice,
 *      and init replaces the whole desktop session;
 *   4. reap orphans: when a process dies its children are re-parented to
 *      init, which collects them once they have exited.
 *
 * Termination is capability based. The desktop's applications are ended
 * through the ark broker, which approves because init contains them
 * (transitively created them); the desktop itself is ended with the process
 * control capability the kernel issued at spawn. A session is torn down
 * leaves first, one process at a time, and nothing is reaped until it has
 * been gone for a moment, so a dying thread is never reclaimed while it is
 * still unwinding on some CPU. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include <emuru/ark.h>

#define MAX_PROCS 128
#define REQUEST_PATH "/home/system/.rice"
#define REAP_DELAY_US 250000ULL

static uint64_t self_pid;
static emuru_process_info list[MAX_PROCS];
static long list_count;

/* Every process init has seen. When one leaves the process list it is
 * collected (if it is - or has become - our child) after REAP_DELAY_US. */
typedef struct { uint64_t pid, gone_us; int tries; } seen_t;
static seen_t seen[MAX_PROCS];
static int seen_count;

static void refresh(void) {
    long n = emuru_system_processes(list, MAX_PROCS);
    list_count = n < 0 ? 0 : n;
}

static int alive(uint64_t pid) {
    for (long i = 0; i < list_count; ++i) if (list[i].pid == pid) return 1;
    return 0;
}

static int path_exists(const char *path) {
    emuru_entry entry;
    return emuru_namespace_describe(emuru_root_namespace(), path, &entry) >= 0 && entry.kind == EMURU_ENTRY_FILE;
}

static int read_name(const char *path, char *out, size_t size) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(out, 1, size - 1, f);
    fclose(f);
    out[n] = 0;
    for (size_t i = 0; i < n; ++i) if (out[i] == '\n' || out[i] == '\r' || out[i] == ' ') { out[i] = 0; break; }
    for (const char *p = out; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) { out[0] = 0; return 0; }
    return out[0] != 0;
}

static void write_name(const char *path, const char *name) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(name, f); fclose(f); }
}

/* "tty" is the text session (/system/bin/tty: one full-screen terminal);
 * every other name is a rice. */
static int rice_path(const char *rice, char *out, size_t size) {
    if (!strcmp(rice, "tty")) snprintf(out, size, "/system/bin/tty");
    else snprintf(out, size, "/system/rices/%s/desktop", rice);
    return path_exists(out);
}

/* Records new pids and collects the ones that have exited. */
static void track_and_reap(uint64_t desktop_pid) {
    uint64_t now = emuru_time_us();
    if (list_count <= 0 || list_count >= MAX_PROCS) return;   /* a truncated list proves nothing */
    for (long i = 0; i < list_count; ++i) {
        uint64_t pid = list[i].pid;
        if (pid == self_pid || pid == desktop_pid) continue;
        int known = 0;
        for (int k = 0; k < seen_count && !known; ++k) if (seen[k].pid == pid) known = 1;
        if (!known && seen_count < MAX_PROCS) seen[seen_count++] = (seen_t){ pid, 0, 0 };
    }
    for (int k = 0; k < seen_count;) {
        if (alive(seen[k].pid)) { seen[k].gone_us = 0; ++k; continue; }
        if (!seen[k].gone_us) seen[k].gone_us = now;
        if (now - seen[k].gone_us >= REAP_DELAY_US) {
            /* Not ours (yet)? Its parent is alive and will reap it, or it
             * dies and hands it to us; retry for a while, then forget. */
            long r = emuru_process_reap(seen[k].pid);
            if (r < 0 && emuru_process_wait(seen[k].pid) >= 0) r = emuru_process_reap(seen[k].pid);
            if (r >= 0 || ++seen[k].tries > 40) { seen[k] = seen[--seen_count]; continue; }
            seen[k].gone_us = now - REAP_DELAY_US + 200000;   /* retry in 200 ms */
        }
        ++k;
    }
}

static int wait_gone(uint64_t pid, uint64_t timeout_us) {
    uint64_t start = emuru_time_us();
    for (;;) {
        refresh();
        if (list_count > 0 && !alive(pid)) return 1;
        if (emuru_time_us() - start > timeout_us) return 0;
        emuru_sleep_us(10000);
    }
}

typedef struct { emuru_process proc; int running, stopping; uint64_t started_us, stop_us; } desktop_t;

/* Ends the desktop session: every descendant leaves first, deepest first,
 * one at a time through the ark broker (approved by containment), then the
 * desktop through its control capability. */
static void stop_desktop(desktop_t *d) {
    if (!d->running || d->stopping) return;
    d->stopping = 1;
    d->stop_us = emuru_time_us();
    refresh();
    uint64_t doomed[MAX_PROCS];
    int count = 0;
    doomed[count++] = d->proc.pid;
    for (int i = 0; i < count; ++i)
        for (long k = 0; k < list_count; ++k)
            if (list[k].parent == doomed[i] && list[k].pid != self_pid && count < MAX_PROCS) doomed[count++] = list[k].pid;
    for (int i = count - 1; i > 0; --i) {
        char reply[256];
        long r = emuru_ark_simple(ARK_TERMINATE, doomed[i], 0, 0, reply, sizeof(reply));
        if (r < 0) emuru_log("init: terminate %llu -> %s", (unsigned long long)doomed[i], reply);
        else if (!wait_gone(doomed[i], 1500000)) emuru_log("init: pid %llu still running", (unsigned long long)doomed[i]);
    }
    emuru_process_terminate(&d->proc);
    if (!wait_gone(d->proc.pid, 3000000)) emuru_log("init: desktop pid %llu is slow to exit", (unsigned long long)d->proc.pid);
}

static int start_desktop(desktop_t *d, const char *rice) {
    const emuru_environment *env = emuru_env();
    char path[96];
    if (!rice_path(rice, path, sizeof(path))) snprintf(path, sizeof(path), "/system/desktop");
    emuru_setenv("RICE", rice);
    /* The first desktop of the boot plays the title (desk_intro). */
    static int intro_played;
    int first = strcmp(rice, "tty") && !intro_played;
    if (first) intro_played = 1;
    emuru_setenv("EMURU_INTRO", first ? "1" : "0");
    emuru_setenv("HOME", "/home/system");
    emuru_setenv("PWD", "/home/system");
    emuru_setenv("USER", "system");
    emuru_setenv("PATH", "/system/bin:/system/apps");
    /* The desktop runs as the machine owner when they opted into auto-login;
     * on a fresh machine it runs as the system until `ark setup`. Either way
     * init itself stays the system principal. */
    char who[128];
    if (env->ark && emuru_ark_simple(ARK_AUTOLOGIN, 0, 0, 0, who, sizeof(who)) == 0 && !strncmp(who, "session=", 8)) {
        /* Reply: "session=NAME\nhome=/home/NAME\n". */
        char *home = strstr(who, "\nhome=");
        char *end = strchr(who, '\n');
        if (end) *end = 0;
        emuru_setenv("USER", who + 8);
        if (home) {
            home += 6;
            char *nl = strchr(home, '\n');
            if (nl) *nl = 0;
            emuru_setenv("HOME", home);
            emuru_setenv("PWD", home);
        }
    }
    unsigned grants = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LAUNCHER |
                      EMURU_GRANT_GPU | EMURU_GRANT_INPUT | (env->ark ? EMURU_GRANT_ARK | EMURU_GRANT_TRACE : 0) |
                      (env->network ? EMURU_GRANT_NETWORK : 0) | (env->topics ? EMURU_GRANT_TOPICS : 0);
    memset(&d->proc, 0, sizeof(d->proc));
    long r = emuru_process_spawn(path, "", grants, (emuru_pipe){ 0 }, &d->proc);
    if (r < 0) {
        emuru_log("init: cannot start %s (%ld)", path, r);
        return -1;
    }
    d->running = 1;
    d->stopping = 0;
    d->started_us = emuru_time_us();
    emuru_log("init: desktop '%s' started pid=%llu", rice, (unsigned long long)d->proc.pid);
    return 0;
}

/* Desktops write status lines to stdout. Nobody else reads that pipe, and a
 * full pipe would block the desktop inside printf (a frozen, blank screen),
 * so init forwards every line to the system log. */
static void drain_output(desktop_t *d) {
    static char line[240];
    static size_t used;
    char buffer[512];
    long n;
    if (!d->running || !d->proc.output.token) return;
    while ((n = emuru_pipe_read(d->proc.output, buffer, sizeof(buffer))) > 0) {
        for (long i = 0; i < n; ++i) {
            if (buffer[i] != '\n' && used < sizeof(line) - 1) { line[used++] = buffer[i]; continue; }
            line[used] = 0;
            if (used) emuru_log("%s", line);
            used = 0;
        }
    }
}

/* The desktop has left the process list: collect it and release its handles. */
static void desktop_exited(desktop_t *d) {
    /* Give its thread a moment to leave the CPU before reclaiming it. */
    emuru_sleep_us(REAP_DELAY_US);
    emuru_process_wait(d->proc.pid);
    emuru_process_reap(d->proc.pid);
    if (d->proc.output.token) emuru_object_close(d->proc.output.token);
    if (d->proc.control) emuru_object_close(d->proc.control);
    d->running = 0;
}

int main(void) {
    const emuru_environment *env = emuru_env();
    self_pid = env->pid;
    /* The desktop this image was built for starts first. `desktop stop` or
     * Ctrl+Shift+F12 asks for the text session through the request file, and
     * a desktop that keeps crashing falls back to it. */
    char current[48] = "tty", fallback[48] = "tty", path[96];
    if (!read_name("/system/rice/default", current, sizeof(current)) || !rice_path(current, path, sizeof(path)))
        emuru_strlcpy(current, "tty", sizeof(current));
    write_name(REQUEST_PATH, current);
    emuru_log("init: pid %llu, rice '%s', ark=%s", (unsigned long long)self_pid, current, env->ark ? "yes" : "no");

    desktop_t desktop;
    memset(&desktop, 0, sizeof(desktop));
    int crashes = 0;
    uint64_t last_crash_us = 0, last_request_check = 0;

    for (;;) {
        if (!desktop.running && start_desktop(&desktop, current) < 0) {
            emuru_sleep_us(1000000);
            if (fallback[0] && strcmp(current, fallback)) emuru_strlcpy(current, fallback, sizeof(current));
            continue;
        }
        uint64_t now = emuru_time_us();
        drain_output(&desktop);
        refresh();
        track_and_reap(desktop.proc.pid);

        /* Desktop gone: a finished switch, or a crash to recover from. */
        if (list_count > 0 && !alive(desktop.proc.pid)) {
            int switching = desktop.stopping;
            desktop_exited(&desktop);
            if (switching) {
                crashes = 0;
                emuru_log("init: switching to rice '%s'", current);
                continue;
            }
            if (now - desktop.started_us < 8000000) {
                if (now - last_crash_us > 60000000) crashes = 0;
                ++crashes;
                last_crash_us = now;
            } else crashes = 0;
            emuru_log("init: desktop '%s' exited (crashes=%d)", current, crashes);
            if (crashes >= 3 && fallback[0] && strcmp(current, fallback)) {
                emuru_log("init: falling back to '%s'", fallback);
                emuru_strlcpy(current, fallback, sizeof(current));
                write_name(REQUEST_PATH, current);
                crashes = 0;
            }
            emuru_sleep_us(crashes ? 500000 : 50000);
            continue;
        }

        /* Someone asked for another rice. */
        if (!desktop.stopping && now - last_request_check > 200000) {
            last_request_check = now;
            char requested[48];
            if (read_name(REQUEST_PATH, requested, sizeof(requested)) && strcmp(requested, current)) {
                if (rice_path(requested, path, sizeof(path))) {
                    emuru_log("init: switching rice '%s' -> '%s'", current, requested);
                    emuru_strlcpy(current, requested, sizeof(current));
                    stop_desktop(&desktop);
                    continue;
                }
                emuru_log("init: ignoring request for unknown rice '%s'", requested);
                write_name(REQUEST_PATH, current);
            }
        }
        /* A desktop that has not exited yet is asked again every few seconds. */
        if (desktop.stopping && now - desktop.stop_us > 3000000) {
            desktop.stop_us = now;
            emuru_process_terminate(&desktop.proc);
        }
        emuru_sleep_us(50000);
    }
}
