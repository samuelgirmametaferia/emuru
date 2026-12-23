/* mcpd - lets an AI agent on another computer work on this one.
 *
 * A Model Context Protocol server: JSON-RPC 2.0 over HTTP. It holds no
 * authority of its own to be tricked into using. It runs as an agent, so a
 * tool call can do exactly what the agent's file grants, and the refusals the
 * client reads are the kernel's.
 *
 *     agent start /home/system/agents/cell.agent
 *
 * There is no TLS here. Keep the port on a trusted link (QEMU's hostfwd to
 * 127.0.0.1, or a tunnel); the bearer token only tells clients apart. */
#include "cu.h"
#include "../robot/arm.h"
#include <emuru/ark.h>
#include <emuru/net.h>
#include <emuru/topic.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define MAX_REQUEST (256u << 10)
#define COMMAND_PERIOD_US 20000

/* ---- a growing string --------------------------------------------------------- */

typedef struct { char *p; size_t n, room; } text;

static void put(text *t, const char *s, size_t n) {
    if (t->n + n + 1 > t->room) {
        size_t room = (t->n + n + 1) * 2;
        char *p = realloc(t->p, room);
        if (!p) return;
        t->p = p;
        t->room = room;
    }
    memcpy(t->p + t->n, s, n);
    t->n += n;
    t->p[t->n] = 0;
}

static void putf(text *t, const char *format, ...) {
    char line[1024];
    va_list a;
    va_start(a, format);
    int n = vsnprintf(line, sizeof(line), format, a);
    va_end(a);
    if (n > 0) put(t, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

static void put_json(text *t, const char *s) {
    put(t, "\"", 1);
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; put(t, e, 2); }
        else if (c == '\n') put(t, "\\n", 2);
        else if (c == '\t') put(t, "\\t", 2);
        else if (c < 0x20 || c == 0x7f) putf(t, "\\u%04x", c);
        else put(t, s, 1);
    }
    put(t, "\"", 1);
}

/* ---- reading JSON ----------------------------------------------------------------
 * Values are pointers into the request. `skip` is the only parser: it returns
 * the end of a value, or 0 if there is none, and never runs past the NUL. */

static const char *space(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    return p;
}

static const char *skip_string(const char *p) {
    if (*p != '"') return 0;
    for (++p; *p != '"'; ++p) {
        if (*p == '\\' && p[1]) ++p;
        if (!*p) return 0;
    }
    return p + 1;
}

static const char *skip(const char *p, int depth) {
    p = space(p);
    if (*p == '"') return skip_string(p);
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        if (depth > 32) return 0;
        p = space(p + 1);
        if (*p == close) return p + 1;
        for (;;) {
            if (close == '}') {
                if (!(p = skip_string(space(p)))) return 0;
                p = space(p);
                if (*p++ != ':') return 0;
            }
            if (!(p = skip(p, depth + 1))) return 0;
            p = space(p);
            if (*p == close) return p + 1;
            if (*p++ != ',') return 0;
        }
    }
    const char *start = p;
    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || *p == '-' || *p == '+' || *p == '.' || *p == 'E') ++p;
    return p > start ? p : 0;
}

static const char *member(const char *object, const char *key) {
    if (!object) return 0;
    const char *p = space(object);
    if (*p != '{') return 0;
    size_t k = strlen(key);
    p = space(p + 1);
    while (*p == '"') {
        const char *end = skip_string(p);
        if (!end) return 0;
        int same = (size_t)(end - p) == k + 2 && !memcmp(p + 1, key, k);
        p = space(end);
        if (*p++ != ':') return 0;
        p = space(p);
        if (same) return p;
        if (!(p = skip(p, 0))) return 0;
        p = space(p);
        if (*p == ',') p = space(p + 1);
    }
    return 0;
}

static int hex4(const char *p, unsigned *out) {
    *out = 0;
    for (int i = 0; i < 4; ++i) {
        char c = p[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        *out = *out << 4 | (unsigned)d;
    }
    return 1;
}

/* Decodes a string value into a fresh buffer; 0 if it is not a string. */
static char *string_of(const char *p) {
    const char *end = p ? skip_string(p) : 0;
    if (!end) return 0;
    char *out = malloc((size_t)(end - p) + 1), *o = out;
    if (!out) return 0;
    for (++p; p < end - 1; ++p) {
        if (*p != '\\') { *o++ = *p; continue; }
        unsigned v, low;
        switch (*++p) {
        case 'n': *o++ = '\n'; break;
        case 't': *o++ = '\t'; break;
        case 'r': *o++ = '\r'; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'u':
            if (!hex4(p + 1, &v)) break;
            p += 4;
            if (v >= 0xd800 && v < 0xdc00 && p[1] == '\\' && p[2] == 'u' && hex4(p + 3, &low)) {
                v = 0x10000 + ((v - 0xd800) << 10) + (low & 0x3ff);
                p += 6;
            }
            if (v < 0x80) *o++ = (char)(v ? v : ' ');
            else if (v < 0x800) { *o++ = (char)(0xc0 | v >> 6); *o++ = (char)(0x80 | (v & 63)); }
            else if (v < 0x10000) { *o++ = (char)(0xe0 | v >> 12); *o++ = (char)(0x80 | (v >> 6 & 63)); *o++ = (char)(0x80 | (v & 63)); }
            else { *o++ = (char)(0xf0 | v >> 18); *o++ = (char)(0x80 | (v >> 12 & 63)); *o++ = (char)(0x80 | (v >> 6 & 63)); *o++ = (char)(0x80 | (v & 63)); }
            break;
        default: *o++ = *p;
        }
    }
    *o = 0;
    return out;
}

static int number_of(const char *object, const char *key, double *out) {
    const char *p = member(object, key);
    if (!p || !((*p >= '0' && *p <= '9') || *p == '-')) return 0;
    *out = strtod(p, 0);
    return 1;
}

/* ---- tools ------------------------------------------------------------------------- */

static const char *why(long r) {
    switch (r) {
    case EMURU_EPERM: return "denied by the kernel: this agent was not granted that";
    case EMURU_ENOENT: return "no such file or directory";
    case EMURU_EBUSY: return "somebody with precedence is moving the arm";
    case EMURU_ENOMEM: return "out of memory, or the agent's budget is spent";
    default: return "failed";
    }
}

static int refuse(text *out, const char *what, long r) {
    putf(out, "%s: %s (%ld)", what, why(r), r);
    return 0;
}

static int tool_authority(const char *args, text *out) {
    (void)args;
    static char reply[8192];
    long r = emuru_ark_simple(ARK_AGENT_SHOW, 0, "", "", reply, sizeof(reply));
    if (r < 0) return refuse(out, "authority", r);
    put(out, reply, strlen(reply));
    return 1;
}

static int tool_list(const char *args, text *out) {
    char *path = string_of(member(args, "path"));
    if (!path) { putf(out, "path is required"); return 0; }
    static emuru_entry entries[256];
    long n = emuru_namespace_list(emuru_root_namespace(), path, entries, 256);
    int ok = n >= 0;
    if (!ok) refuse(out, path, n);
    for (long i = 0; i < n; ++i)
        putf(out, "%s%s\t%llu\n", entries[i].name, entries[i].kind == EMURU_ENTRY_DIRECTORY ? "/" : "", (unsigned long long)entries[i].size);
    if (n == 0) putf(out, "(empty)");
    free(path);
    return ok;
}

static int tool_read(const char *args, text *out) {
    char *path = string_of(member(args, "path"));
    if (!path) { putf(out, "path is required"); return 0; }
    emuru_file f;
    long r = emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_READ, &f);
    int ok = r >= 0;
    if (!ok) refuse(out, path, r);
    else {
        static char block[4096];
        for (uint64_t at = 0; at < 65536 && (r = emuru_file_read(f, at, block, sizeof(block))) > 0; at += (uint64_t)r)
            put(out, block, strnlen(block, (size_t)r));
        emuru_object_close(f.token);
    }
    free(path);
    return ok;
}

static int tool_write(const char *args, text *out) {
    char *path = string_of(member(args, "path")), *body = string_of(member(args, "text"));
    int ok = 0;
    if (!path || !body) putf(out, "path and text are required");
    else {
        emuru_file f;
        long r = emuru_namespace_open(emuru_root_namespace(), path, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f);
        size_t length = strlen(body), at = 0;
        if (r >= 0) {
            while (at < length && (r = emuru_file_write(f, at, body + at, length - at > 4096 ? 4096 : length - at)) > 0) at += (size_t)r;
            emuru_object_close(f.token);
        }
        ok = r >= 0;
        if (ok) putf(out, "wrote %lu bytes to %s", (unsigned long)length, path);
        else refuse(out, path, r);
    }
    free(path);
    free(body);
    return ok;
}

static int tool_run(const char *args, text *out) {
    char *program = string_of(member(args, "program")), *arguments = string_of(member(args, "arguments"));
    int ok = 0;
    if (!program) putf(out, "program is required");
    else {
        emuru_process p;
        emuru_pipe none = { 0 };
        long r = emuru_process_spawn(program, arguments ? arguments : "", EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE, none, &p);
        if (r < 0) refuse(out, program, r);
        else {
            static char block[2048];
            uint64_t limit = emuru_time_us() + 20000000;
            while (emuru_time_us() < limit && out->n < 65536) {
                long n = emuru_pipe_read(p.output, block, sizeof(block));
                if (n > 0) put(out, block, strnlen(block, (size_t)n));
                else if (n == EMURU_EAGAIN) emuru_pipe_wait(p.output, 50000);
                else break;
            }
            long status;
            while ((status = emuru_process_wait(p.pid)) == EMURU_EAGAIN && emuru_time_us() < limit) emuru_sleep_us(1000);
            if (status == EMURU_EAGAIN) { emuru_process_terminate(&p); putf(out, "\n[ended after 20 s]"); }
            else emuru_process_reap(p.pid);
            emuru_object_close(p.output.token);
            if (p.control) emuru_object_close(p.control);
            putf(out, "\n[exit status %ld]", status);
            ok = status == 0;
        }
    }
    free(program);
    free(arguments);
    return ok;
}

static int tool_topics(const char *args, text *out) {
    (void)args;
    static char list[8192];
    long r = emuru_topic_list(list, sizeof(list));
    if (r < 0) return refuse(out, "topics", r);
    putf(out, "name\tkind\tbytes\trecords\tpublishers\tsubscribers\theld by\n");
    put(out, list, strlen(list));
    return 1;
}

/* ---- the arm ---- */

static emuru_topic command, state;

static long arm_open(void) {
    if (!state.token) {
        long r = emuru_topic_subscribe(ARM_STATE, &state);
        if (r < 0) return r;
    }
    return 0;
}

static int arm_read(arm_state *s) {
    emuru_record record;
    state.count = 0;
    for (int tries = 0; tries < 100; ++tries) {
        if (emuru_topic_latest(&state, &record)) {
            memcpy(s, record.data, sizeof(*s));
            if (emuru_record_valid(&state, &record)) return 1;
        }
        state.count = 0;
        emuru_sleep_us(1000);
    }
    return 0;
}

static void arm_print(const arm_state *s, text *out) {
    putf(out, "tip x=%.3f y=%.3f z=%.3f (metres, from the arm's base; z is up from the table)\njoints", s->tip[0], s->tip[1], s->tip[2]);
    for (int i = 0; i < ARM_AXES; ++i) putf(out, " %s=%.3f", arm_axis_names[i], s->position[i]);
    static const char *names[ARM_BLOCKS] = { "yellow", "blue", "green" };
    for (int i = 0; i < ARM_BLOCKS; ++i)
        putf(out, "\n%s block x=%.3f y=%.3f z=%.3f%s", names[i], s->block[i][0], s->block[i][1], s->block[i][2], s->gripped == i ? " (in the hand)" : "");
    putf(out, "\nblocks are %.3f m cubes", ARM_BLOCK);
}

static int tool_arm(const char *args, text *out) {
    (void)args;
    arm_state s;
    long r = arm_open();
    if (r < 0) return refuse(out, ARM_STATE, r);
    if (!arm_read(&s)) { putf(out, "the arm is not reporting; is armd running?"); return 0; }
    arm_print(&s, out);
    return 1;
}

/* Walks the joints from where they are to `goal`, saying what the kernel
 * changed on the way. */
static int arm_go(const double *goal, double speed, text *out) {
    long r = arm_open();
    if (!r && !command.token) r = emuru_topic_command_open(ARM_COMMAND, &command);
    if (r < 0) return refuse(out, ARM_COMMAND, r);
    arm_state s;
    if (!arm_read(&s)) { putf(out, "the arm is not reporting; is armd running?"); return 0; }
    double at[ARM_AXES], longest = 0;
    memcpy(at, s.target, sizeof(at));
    for (int i = 0; i < ARM_AXES; ++i) {
        double t = fabs(goal[i] - at[i]) / (arm_rate[i] * speed);
        if (t > longest) longest = t;
    }
    int steps = (int)(longest * 1e6 / COMMAND_PERIOD_US) + 1, limited = 0;
    /* The grant may be slower than we planned: keep asking for the goal until
     * the arm stops getting closer. */
    double before = 1e9;
    for (int i = 1; i <= steps + 1500; ++i) {
        double want[ARM_AXES], part = i < steps ? (double)i / steps : 1;
        part = part * part * (3 - 2 * part);
        for (int a = 0; a < ARM_AXES; ++a) want[a] = at[a] + (goal[a] - at[a]) * part;
        r = emuru_topic_command(&command, want, ARM_AXES);
        if (r < 0 && r != EMURU_EAGAIN) { emuru_topic_release(&command); return refuse(out, "the move stopped", r); }
        limited |= r == 1;
        emuru_sleep_us(COMMAND_PERIOD_US);
        if (i < steps || i % 10) continue;
        arm_read(&s);
        double away = 0;
        for (int a = 0; a < ARM_AXES; ++a) away += fabs(goal[a] - s.position[a]);
        if (away < 0.004 || before - away < 0.001) break;
        before = away;
    }
    emuru_topic_release(&command);
    arm_read(&s);
    int reached = 1;
    for (int a = 0; a < ARM_AXES; ++a) {
        if (fabs(goal[a] - s.position[a]) < 0.02) continue;
        if (reached) putf(out, "The arm did not get there. The kernel held it to this agent's grant:\n");
        putf(out, "  %s stopped at %.3f, asked for %.3f\n", arm_axis_names[a], s.position[a], goal[a]);
        reached = 0;
    }
    if (reached) putf(out, limited ? "Reached, at the speed this agent is allowed.\n" : "Reached.\n");
    if (command.shadow) putf(out, "This was a rehearsal: the grant sends commands to %s.shadow.\n", ARM_COMMAND);
    arm_print(&s, out);
    return reached;
}

static int tool_joints(const char *args, text *out) {
    arm_state s;
    long r = arm_open();
    if (r < 0) return refuse(out, ARM_STATE, r);
    if (!arm_read(&s)) { putf(out, "the arm is not reporting; is armd running?"); return 0; }
    double goal[ARM_AXES], speed = 0.5;
    memcpy(goal, s.target, sizeof(goal));
    for (int i = 0; i < ARM_AXES; ++i) number_of(args, arm_axis_names[i], &goal[i]);
    number_of(args, "speed", &speed);
    return arm_go(goal, speed < 0.02 ? 0.02 : speed > 1 ? 1 : speed, out);
}

static int tool_reach(const char *args, text *out) {
    arm_state s;
    long r = arm_open();
    if (r < 0) return refuse(out, ARM_STATE, r);
    if (!arm_read(&s)) { putf(out, "the arm is not reporting; is armd running?"); return 0; }
    double x, y, z, speed = 0.5, goal[ARM_AXES];
    if (!number_of(args, "x", &x) || !number_of(args, "y", &y) || !number_of(args, "z", &z)) { putf(out, "x, y and z are required"); return 0; }
    memcpy(goal, s.target, sizeof(goal));
    if (!arm_solve(x, y, z, goal)) { putf(out, "The arm cannot reach that point with its hand pointing down."); return 0; }
    number_of(args, "speed", &speed);
    return arm_go(goal, speed < 0.02 ? 0.02 : speed > 1 ? 1 : speed, out);
}

static int tool_grip(const char *args, text *out) {
    arm_state s;
    long r = arm_open();
    if (r < 0) return refuse(out, ARM_STATE, r);
    if (!arm_read(&s)) { putf(out, "the arm is not reporting; is armd running?"); return 0; }
    double goal[ARM_AXES];
    memcpy(goal, s.target, sizeof(goal));
    const char *closed = member(args, "closed");
    if (!closed) { putf(out, "closed is required"); return 0; }
    goal[ARM_GRIP] = *closed == 't' ? 0.3 : 1.0;
    return arm_go(goal, 0.6, out);
}

/* Puts one grant line to the person this agent acts for, and waits. */
static int tool_ask(const char *args, text *out) {
    char *grant = string_of(member(args, "grant")), *reason = string_of(member(args, "reason"));
    char said[256] = "";
    int allowed = 0;
    if (!grant || !reason) putf(out, "grant and reason are required");
    else {
        long r = emuru_ark_simple(ARK_AGENT_ASK, 0, grant, reason, said, sizeof(said));
        for (int i = 0; r >= 0 && i < 600 && !strncmp(said, "waiting", 7); ++i) {
            emuru_sleep_us(50000);
            r = emuru_ark_simple(ARK_AGENT_ASK, 1, "", "", said, sizeof(said));
        }
        allowed = r >= 0 && !strncmp(said, "allowed", 7);
        if (r < 0) putf(out, "The request was not put: %s", said);
        else if (allowed) {
            /* The old handle carries the old limits. */
            emuru_topic_close(&command);
            memset(&command, 0, sizeof(command));
            putf(out, "Allowed. This is now part of what you may do: %s", grant);
        } else if (!strncmp(said, "refused", 7)) putf(out, "Refused. Work within what you already have.");
        else putf(out, "No answer yet. The question is still in front of them.");
    }
    free(grant);
    free(reason);
    return allowed;
}

#define NO_ARGUMENTS "{\"type\":\"object\",\"properties\":{}}"
#define NUMBER(name, about) "\"" name "\":{\"type\":\"number\",\"description\":\"" about "\"}"
#define STRING(name, about) "\"" name "\":{\"type\":\"string\",\"description\":\"" about "\"}"

static const struct {
    const char *name, *about, *schema;
    int (*call)(const char *args, text *out);
} tools[] = {
    { "authority", "What this agent is allowed to do on this machine, as the kernel holds it: files, programs, network, topics with position and speed limits, and budgets. Read this first.", NO_ARGUMENTS, tool_authority },
    { "ask_human", "Asks the person you act for to add one line to your grant, in the same words `authority` prints, for example: publish /arm/cmd min=-1.2,-0.6,0,-0.4,-3.1,0 max=1.2,1.6,2.6,2.8,3.1,1 rate=0.8 hz=100 lease=200 mode=clamp. They see the line and your reason, and decide. Waits up to 30 seconds.",
      "{\"type\":\"object\",\"properties\":{" STRING("grant", "one grant line") "," STRING("reason", "why, in one short sentence") "},\"required\":[\"grant\",\"reason\"]}", tool_ask },
    { "arm_state", "Where the robot arm's tip and joints are, and where the three blocks are.", NO_ARGUMENTS, tool_arm },
    { "arm_reach", "Moves the arm's tip to a point with the hand pointing straight down, and waits for it. The kernel limits where and how fast. To pick up a block, open the grip, go above it, go down to its centre, then close.",
      "{\"type\":\"object\",\"properties\":{" NUMBER("x", "metres, forward") "," NUMBER("y", "metres, left") "," NUMBER("z", "metres above the table") "," NUMBER("speed", "fraction of full speed, 0.02 to 1") "},\"required\":[\"x\",\"y\",\"z\"]}", tool_reach },
    { "arm_joints", "Moves the named joints to angles in radians and waits. Joints left out stay where they are.",
      "{\"type\":\"object\",\"properties\":{" NUMBER("yaw", "") "," NUMBER("shoulder", "") "," NUMBER("elbow", "") "," NUMBER("wrist", "") "," NUMBER("roll", "") "," NUMBER("speed", "fraction of full speed") "}}", tool_joints },
    { "arm_grip", "Opens or closes the hand.", "{\"type\":\"object\",\"properties\":{\"closed\":{\"type\":\"boolean\"}},\"required\":[\"closed\"]}", tool_grip },
    { "topics", "The live data streams and actuators on this machine, and who holds each actuator.", NO_ARGUMENTS, tool_topics },
    { "list_directory", "Lists a directory: names and sizes.", "{\"type\":\"object\",\"properties\":{" STRING("path", "absolute path") "},\"required\":[\"path\"]}", tool_list },
    { "read_file", "Reads a text file (the first 64 KiB).", "{\"type\":\"object\",\"properties\":{" STRING("path", "absolute path") "},\"required\":[\"path\"]}", tool_read },
    { "write_file", "Creates or replaces a text file.", "{\"type\":\"object\",\"properties\":{" STRING("path", "absolute path") "," STRING("text", "the whole new content") "},\"required\":[\"path\",\"text\"]}", tool_write },
    { "run_program", "Runs a program and returns what it printed.", "{\"type\":\"object\",\"properties\":{" STRING("program", "absolute path, such as /system/bin/ls") "," STRING("arguments", "arguments, shell-quoted") "},\"required\":[\"program\"]}", tool_run },
};
#define TOOLS (sizeof(tools) / sizeof(tools[0]))

/* ---- JSON-RPC ------------------------------------------------------------------------ */

/* Answers one message. Returns 0 for a notification, which gets no answer. */
static int answer(const char *message, text *out) {
    const char *id = member(message, "id"), *end = id ? skip(id, 0) : 0;
    char *method = string_of(member(message, "method"));
    if (method && !end) { free(method); return 0; }
    if (!method) {
        putf(out, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,\"message\":\"not a request\"}}");
        return 1;
    }
    const char *params = member(message, "params");
    putf(out, "{\"jsonrpc\":\"2.0\",\"id\":");
    put(out, id, (size_t)(end - id));
    if (!strcmp(method, "initialize")) {
        char *version = string_of(member(params, "protocolVersion"));
        putf(out, ",\"result\":{\"protocolVersion\":");
        put_json(out, version ? version : "2025-06-18");
        putf(out, ",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"emuru\",\"version\":\"1\"},\"instructions\":");
        put_json(out, "This is an Emuru machine with a robot arm. You act as an agent with a written grant; call `authority` to read it. "
                      "Limits are enforced by the kernel, so a refused or shortened move is an answer, not a fault to work around.");
        putf(out, "}}");
        free(version);
    } else if (!strcmp(method, "ping")) {
        putf(out, ",\"result\":{}}");
    } else if (!strcmp(method, "tools/list")) {
        putf(out, ",\"result\":{\"tools\":[");
        for (unsigned i = 0; i < TOOLS; ++i) {
            if (i) put(out, ",", 1);
            putf(out, "{\"name\":\"%s\",\"description\":", tools[i].name);
            put_json(out, tools[i].about);
            put(out, ",\"inputSchema\":", 15);
            put(out, tools[i].schema, strlen(tools[i].schema));
            put(out, "}", 1);
        }
        putf(out, "]}}");
    } else if (!strcmp(method, "tools/call")) {
        char *name = string_of(member(params, "name"));
        const char *args = member(params, "arguments");
        unsigned i = 0;
        while (i < TOOLS && (!name || strcmp(name, tools[i].name))) ++i;
        if (i == TOOLS) putf(out, ",\"error\":{\"code\":-32602,\"message\":\"no such tool\"}}");
        else {
            text said = { 0 };
            uint64_t began = emuru_time_us();
            int ok = tools[i].call(args ? args : "{}", &said);
            printf("mcpd: %-14s %s  %.1f ms\n", tools[i].name, ok ? "ok    " : "failed", (double)(emuru_time_us() - began) / 1000.0);
            fflush(stdout);
            putf(out, ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":");
            put_json(out, said.p ? said.p : "");
            putf(out, "}],\"isError\":%s}}", ok ? "false" : "true");
            free(said.p);
        }
        free(name);
    } else {
        putf(out, ",\"error\":{\"code\":-32601,\"message\":\"no such method\"}}");
    }
    free(method);
    return 1;
}

/* ---- HTTP ------------------------------------------------------------------------------- */

/* The value of a header inside [head, end), or 0. */
static const char *header(const char *head, const char *end, const char *name, size_t *length) {
    size_t k = strlen(name);
    for (const char *p = head; p < end;) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol > end) eol = end;
        if ((size_t)(eol - p) > k && p[k] == ':') {
            size_t i = 0;
            while (i < k && (p[i] | 32) == (name[i] | 32)) ++i;
            if (i == k) {
                const char *v = p + k + 1;
                while (v < eol && *v == ' ') ++v;
                *length = (size_t)(eol - v);
                return v;
            }
        }
        p = eol + 2;
    }
    return 0;
}

static void respond(emuru_tcp c, const char *status, const char *extra, const char *body, size_t length) {
    char head[256];
    int n = snprintf(head, sizeof(head), "HTTP/1.1 %s\r\n%sContent-Type: application/json\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n",
                     status, extra, (unsigned long)length);
    if (emuru_tcp_send_all(c, head, (size_t)n) >= 0 && length) emuru_tcp_send_all(c, body, length);
}

static int authorized(const char *value, size_t length, const char *token) {
    size_t k = strlen(token);
    if (!value || length != k + 7 || strncmp(value, "Bearer ", 7)) return 0;
    unsigned char difference = 0;
    for (size_t i = 0; i < k; ++i) difference |= (unsigned char)(value[7 + i] ^ token[i]);
    return !difference;
}

static void serve(emuru_tcp c, char *buffer, const char *token) {
    size_t have = 0, need = 0;
    char *body = 0;
    uint64_t limit = emuru_time_us() + 10000000;
    while (!body || have < need) {
        if (emuru_time_us() > limit) return;
        long n = emuru_tcp_recv(c, buffer + have, MAX_REQUEST - have);
        if (n == EMURU_EAGAIN) { emuru_tcp_wait(c, 100000); continue; }
        if (n <= 0) return;
        have += (size_t)n;
        buffer[have] = 0;
        if (!body) {
            char *end = strstr(buffer, "\r\n\r\n");
            if (!end) {
                if (have > 16384) { respond(c, "431 Request Header Fields Too Large", "", "", 0); return; }
                continue;
            }
            body = end + 4;
            size_t length = 0;
            const char *v = header(buffer, end, "Content-Length", &length);
            unsigned long size = v ? strtoul(v, 0, 10) : 0;
            if (size > MAX_REQUEST - (size_t)(body - buffer) - 1) { respond(c, "413 Content Too Large", "", "", 0); return; }
            need = (size_t)(body - buffer) + size;
            /* A page in somebody's browser must not be able to talk to us. */
            if (header(buffer, end, "Origin", &length)) { respond(c, "403 Forbidden", "", "", 0); return; }
            v = header(buffer, end, "Authorization", &length);
            if (!authorized(v, length, token)) {
                respond(c, "401 Unauthorized", "WWW-Authenticate: Bearer\r\n", "", 0);
                return;
            }
            if (strncmp(buffer, "POST ", 5)) { respond(c, "405 Method Not Allowed", "Allow: POST\r\n", "", 0); return; }
        }
    }
    buffer[need] = 0;
    text out = { 0 };
    if (!skip(body, 0)) {
        static const char bad[] = "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"not JSON\"}}";
        respond(c, "400 Bad Request", "", bad, sizeof(bad) - 1);
    } else if (answer(body, &out)) respond(c, "200 OK", "", out.p, out.n);
    else respond(c, "202 Accepted", "", "", 0);
    free(out.p);
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: mcpd PORT   (started by `agent start`, which supplies AGENT_TOKEN)\n")) return 0;
    const char *token = getenv("AGENT_TOKEN");
    unsigned long port = argc > 1 ? strtoul(argv[1], 0, 10) : 7700;
    if (!token || strlen(token) < 16) { cu_error("mcpd", "AGENT_TOKEN must be set to at least 16 characters"); return 1; }
    if (!port || port > 65535) { cu_error("mcpd", "bad port"); return 2; }
    emuru_tcp_listener listener;
    long r = emuru_tcp_listen((uint16_t)port, &listener);
    if (r < 0) { cu_error("mcpd", "cannot listen on %lu: %s (%ld)", port, why(r), r); return 1; }
    printf("mcpd: listening on port %lu\nmcpd: token %s\n", port, token);
    fflush(stdout);
    char *buffer = malloc(MAX_REQUEST + 1);
    if (!buffer) return 1;
    for (;;) {
        emuru_tcp c;
        r = emuru_tcp_accept(listener, 1000000, &c);
        if (r == EMURU_EAGAIN) continue;
        if (r < 0) { cu_error("mcpd", "accept: %s (%ld)", why(r), r); return 1; }
        serve(c, buffer, token);
        emuru_tcp_close(c);
    }
}
