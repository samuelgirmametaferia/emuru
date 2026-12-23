/* Workcell - the arm, path traced from the state it publishes, beside the
 * grants that decide who may move it and how far.
 *
 * This window has no special access. It subscribes to /arm/state like any
 * program, asks the broker what agents were granted, and moves the arm the
 * same way an agent does: by sending commands the kernel checks. */
#include <emuru/object.h>
#include "kit.h"
#include "../ui/tracer.h"
#include <emuru/ark.h>
#include <emuru/bootstrap.h>
#include <emuru/topic.h>
#include <stdlib.h>

#define PANEL 372
#define AGENT_FILE "/home/system/agents/cell.agent"

static tracer rays;
static int gpu;
static scene_camera camera = { -0.55, 0.50, 2.15, { 0.24, 0.0, 0.24 } };
static emuru_topic state_topic, command;
static arm_state arm;
static int have_arm, commanding;
static uint64_t arm_seen;

static struct {
    char name[40], sponsor[40], state[16], text[4096];
    double min[ARM_AXES], max[ARM_AXES];
    int publishes;
} agent;
static char reply[8192];

/* Children whose output is shown, newest line last. */
static struct { emuru_process p; int open; } children[4];
#define LINES 64
static char lines[LINES][128];
static int line_count, partial;
static float drag_x, drag_y;
static uint64_t touched_us, clamped_before;
static double frame_ms;

static void say(const char *text) {
    snprintf(lines[line_count++ % LINES], sizeof(lines[0]), "%s", text);
    partial = 0;
}

static void collect(const char *data, long n) {
    for (long i = 0; i < n; ++i) {
        char *line = lines[(line_count - 1 + LINES) % LINES];
        if (data[i] == '\n') { partial = 0; continue; }
        if (!partial) { say(""); line = lines[(line_count - 1) % LINES]; partial = 1; }
        size_t used = strlen(line);
        if (data[i] == '\t' || (unsigned char)data[i] >= ' ') if (used + 1 < sizeof(lines[0])) { line[used] = data[i]; line[used + 1] = 0; }
    }
}

static int run(const char *path, const char *arguments, unsigned grants) {
    for (int i = 0; i < 4; ++i) {
        if (children[i].open) continue;
        emuru_pipe none = { 0 };
        long r = emuru_process_spawn(path, arguments, grants, none, &children[i].p);
        if (r < 0) { char s[96]; snprintf(s, sizeof(s), "%s: refused (%ld)", path, r); say(s); return 0; }
        children[i].open = 1;
        return 1;
    }
    return 0;
}

static void numbers(const char *text, const char *key, double *out, double fill) {
    const char *at = strstr(text, key);
    for (int i = 0; i < ARM_AXES; ++i) out[i] = fill;
    if (!at) return;
    at += strlen(key);
    for (int i = 0; i < ARM_AXES; ++i) {
        char *end;
        out[i] = strtod(at, &end);
        if (end == at || *end != ',') {
            if (!i) for (int k = 1; k < ARM_AXES; ++k) out[k] = out[0];   /* one value for every axis */
            return;
        }
        at = end + 1;
    }
}

static void value_of(const char *text, const char *key, char *out, size_t size) {
    const char *at = strstr(text, key);
    out[0] = 0;
    if (!at) return;
    at += strlen(key);
    size_t n = strcspn(at, "\n");
    if (n >= size) n = size - 1;
    memcpy(out, at, n);
    out[n] = 0;
}

/* The newest agent that may move the arm. */
static void refresh_agent(void) {
    memset(&agent, 0, sizeof(agent));
    if (emuru_ark_simple(ARK_AGENT_LIST, 0, "", "", reply, sizeof(reply)) < 0) return;
    char names[16][40];
    int count = 0;
    for (char *line = strtok(reply, "\n"); line && count < 16; line = strtok(0, "\n")) {
        size_t n = strcspn(line, "\t");
        if (!n || n >= sizeof(names[0])) continue;
        memcpy(names[count], line, n);
        names[count++][n] = 0;
    }
    while (count--) {
        if (emuru_ark_simple(ARK_AGENT_SHOW, 0, names[count], "", reply, sizeof(reply)) < 0) continue;
        /* At a line start: `asks=publish ...` is only a wish. */
        const char *grant = strstr(reply, "\npublish " ARM_COMMAND);
        if (!grant) continue;
        ++grant;
        char wanted[512];
        value_of(grant, "publish ", wanted, sizeof(wanted));
        numbers(wanted, "min=", agent.min, -1e9);
        numbers(wanted, "max=", agent.max, 1e9);
        for (int i = 0; i < ARM_AXES; ++i) {
            if (agent.min[i] < arm_min[i]) agent.min[i] = arm_min[i];
            if (agent.max[i] > arm_max[i]) agent.max[i] = arm_max[i];
        }
        snprintf(agent.name, sizeof(agent.name), "%s", names[count]);
        value_of(reply, "sponsor=", agent.sponsor, sizeof(agent.sponsor));
        value_of(reply, "state=", agent.state, sizeof(agent.state));
        snprintf(agent.text, sizeof(agent.text), "%s", reply);
        agent.publishes = 1;
        return;
    }
}

static int active(void) { return agent.publishes && !strcmp(agent.state, "active"); }

static void revoke(void) {
    long r = emuru_ark_simple(ARK_AGENT_REVOKE, 0, agent.name, "", reply, sizeof(reply));
    char s[128];
    const char *stopped = strstr(reply, "actuators_stopped="), *ns = strstr(reply, "nanoseconds=");
    if (r < 0) snprintf(s, sizeof(s), "revoke refused (%ld)", r);
    else snprintf(s, sizeof(s), "%s revoked: %ld actuator%s held in %.1f us", agent.name, stopped ? atol(stopped + 18) : 0,
                  stopped && atol(stopped + 18) == 1 ? "" : "s", ns ? (double)atol(ns + 12) / 1000 : 0);
    say(s);
    refresh_agent();
}

static int poll(ui_app *app) {
    static uint64_t last;
    char data[512];
    int changed = 0;
    (void)app;
    for (int i = 0; i < 4; ++i) {
        if (!children[i].open) continue;
        for (;;) {
            long n = emuru_pipe_read(children[i].p.output, data, sizeof(data));
            if (n > 0) { collect(data, n); changed = 1; continue; }
            if (n == EMURU_EAGAIN) break;
            emuru_process_wait(children[i].p.pid);
            emuru_object_close(children[i].p.output.token);
            emuru_object_close(children[i].p.control);
            emuru_process_reap(children[i].p.pid);
            children[i].open = 0;
            break;
        }
    }
    uint64_t now = emuru_time_us();
    if (now - last > 400000) { last = now; refresh_agent(); changed = 1; }
    return changed;
}

static void read_arm(void) {
    emuru_record record;
    uint64_t now = emuru_time_us();
    if (!state_topic.token) {
        static uint64_t tried;
        if (now - tried < 300000) return;
        tried = now;
        if (emuru_topic_subscribe(ARM_STATE, &state_topic) < 0) return;
    }
    if (emuru_topic_latest(&state_topic, &record)) {
        arm_state copy;
        memcpy(&copy, record.data, sizeof(copy));
        if (emuru_record_valid(&state_topic, &record)) {
            if (copy.clamped > clamped_before && have_arm) touched_us = now;
            clamped_before = copy.clamped;
            arm = copy;
            have_arm = 1;
            arm_seen = now;
        }
    } else if (have_arm && now - arm_seen > 1000000) {
        /* Its driver is gone; look again. */
        emuru_topic_close(&state_topic);
        memset(&state_topic, 0, sizeof(state_topic));
        have_arm = 0;
    }
}

/* ---- drawing -------------------------------------------------------------- */
static void text(ui_gfx *g, float x, float y, float w, int align, uint32_t color, ui_font *font, const char *s) {
    kit_label(g, font, (ui_rect){ x, y, w, 20 }, align, color, s);
}

/* One joint: what the hardware can do (hairline), what the agent may ask for
 * (solid), where the joint is (tick). Dragging it is a command from you. */
static void axis(ui_app *app, ui_gfx *g, int i, float x, float y, float w) {
    char s[24];
    float left = x + 70, wide = w - 70 - 58;
    double span = arm_max[i] - arm_min[i];
    ui_rect hit = { left - 6, y, wide + 12, 24 };
    text(g, x, y + 2, 66, 0, K.dim, K.small, arm_axis_names[i]);
    ui_fill(g, left, y + 12, wide, 1, K.text);
    ui_fill(g, left, y + 9, 1, 7, K.text);
    ui_fill(g, left + wide, y + 9, 1, 7, K.text);
    if (agent.publishes) {
        float a = left + wide * (float)((agent.min[i] - arm_min[i]) / span), b = left + wide * (float)((agent.max[i] - arm_min[i]) / span);
        if (active()) ui_fill(g, a, y + 9, b - a, 7, K.text);
        else { ui_fill(g, a, y + 9, b - a, 7, K.bg); ui_border(g, a, y + 9, b - a, 7, 1, K.text); }
    }
    if (!have_arm) return;
    double at = kit_clampf((float)((arm.position[i] - arm_min[i]) / span), 0, 1);
    float tick = left + wide * (float)at;
    int over = ui_inside(app, hit);
    if (over && app->mouse_pressed) {
        app->active = (uintptr_t)(100 + i);
        if (!command.token && emuru_topic_command_open(ARM_COMMAND, &command) < 0) say("no right to move the arm");
        commanding = command.token != 0;
    }
    int mine = commanding && app->active == (uintptr_t)(100 + i);
    ui_fill(g, tick - 3, y + 3, 7, 19, K.bg);
    ui_fill(g, tick - 1, y + 4, 3, 17, over || mine ? K.accent : K.text);
    snprintf(s, sizeof(s), "%+.2f", arm.position[i]);
    text(g, x + w - 52, y + 2, 52, 2, K.text, K.mono, s);
    if (mine) {
        double want[ARM_AXES];
        memcpy(want, arm.target, sizeof(want));
        want[i] = arm_min[i] + span * kit_clampf(((float)app->mouse_x - left) / wide, 0, 1);
        emuru_topic_command(&command, want, ARM_AXES);
    }
}

static float heading(ui_gfx *g, float x, float y, float w, const char *left, const char *right) {
    kit_label(g, K.bold, (ui_rect){ x, y, w, 20 }, 0, K.text, left);
    if (right) kit_label(g, K.small, (ui_rect){ x, y, w, 20 }, 2, K.dim, right);
    ui_fill(g, x, y + 24, w, 1, K.text);
    return y + 32;
}

static void figure(ui_gfx *g, float x, float y, float w, const char *name, const char *value, uint32_t color) {
    text(g, x, y, w, 0, K.dim, K.small, name);
    text(g, x, y, w, 2, color, K.mono, value);
}

static void panel(ui_app *app, ui_gfx *g, float x, float w, float h) {
    char s[160];
    float y = 14;
    uint64_t now = emuru_time_us();
    snprintf(s, sizeof(s), agent.publishes ? "agent %s" : "No agent", agent.name);
    y = heading(g, x, y, w, s, agent.publishes ? agent.state : 0);
    if (agent.publishes) {
        /* The grant, in the words the kernel parsed and prints back. */
        const char *p = strstr(agent.text, "state=");
        p = p ? strchr(p, '\n') : 0;
        for (int row = 0; p && *++p && row < 9; ++row) {
            if (!strncmp(p, "asks=", 5) || !strncmp(p, "reason=", 7)) { p = strchr(p, '\n'); --row; continue; }
            size_t n = strcspn(p, "\n");
            snprintf(s, sizeof(s), "%.*s", (int)(n < sizeof(s) - 1 ? n : sizeof(s) - 1), p);
            char *cut = strstr(s, " min=");
            if (cut) { char tail[80]; char *rate = strstr(s, " hz="); snprintf(tail, sizeof(tail), "%s", rate ? rate : ""); snprintf(cut, sizeof(s) - (size_t)(cut - s), "%s", tail); }
            if (!strncmp(s, "budget", 6) || !strncmp(s, "used", 4) || strchr(s, '=') == s + strcspn(s, " =")) break;
            uint32_t color = active() ? K.text : K.faint;
            text(g, x, y, w, 0, color, K.mono, s);
            y += 19;
            p = strchr(p, '\n');
        }
        snprintf(s, sizeof(s), "sponsored by %s", agent.sponsor);
        text(g, x, y, w, 0, K.dim, K.small, s);
        y += 26;
    }
    float half = (w - KIT_GAP) / 2;
    if (!have_arm) {
        if (kit_button(app, g, 1, (ui_rect){ x, y, half, KIT_ROW }, "Power the arm", KIT_PRIMARY))
            run("/system/bin/armd", "armd", EMURU_GRANT_TOPICS);
    } else if (active()) {
        if (kit_button(app, g, 2, (ui_rect){ x, y, half, KIT_ROW }, "Revoke", KIT_PRIMARY)) revoke();
    } else if (kit_button(app, g, 3, (ui_rect){ x, y, half, KIT_ROW }, "Start agent", KIT_BUTTON)) {
        run("/system/bin/agent", "agent start " AGENT_FILE,
            EMURU_GRANT_ARK | EMURU_GRANT_LAUNCHER | EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_NETWORK | EMURU_GRANT_TOPICS);
    }
    y += KIT_ROW + 18;

    y = heading(g, x, y, w, "Joints", "drag one to take over");
    for (int i = 0; i < ARM_AXES; ++i, y += 24) axis(app, g, i, x, y, w);
    y += 12;

    const char *holder = !have_arm ? "" : arm.held || !arm.commands ? "holding" : commanding ? "you" : agent.name;
    y = heading(g, x, y, w, "Commands", holder);
    if (have_arm) {
        snprintf(s, sizeof(s), "%llu", (unsigned long long)arm.commands);
        figure(g, x, y, half - 8, "accepted", s, K.text);
        snprintf(s, sizeof(s), "%llu", (unsigned long long)arm.holds);
        figure(g, x + half + 16, y, half - 8, "holds", s, K.text);
        y += 20;
        snprintf(s, sizeof(s), "%llu", (unsigned long long)arm.clamped);
        figure(g, x, y, half - 8, "limited", s, now - touched_us < 600000 ? K.danger : K.text);
        snprintf(s, sizeof(s), "%u us", arm.late_mean_us);
        figure(g, x + half + 16, y, half - 8, "loop late", s, K.text);
        y += 20;
    }
    if (gpu) {
        snprintf(s, sizeof(s), "%.1f ms", frame_ms);
        figure(g, x, y, half - 8, "frame", s, K.text);
        snprintf(s, sizeof(s), "%u", rays.still < 8 ? 14 : rays.still);
        figure(g, x + half + 16, y, half - 8, "paths / px", s, K.text);
        y += 20;
    }
    y += 12;

    int rows = (int)((h - y - 40) / 17);
    if (rows > 1 && line_count) {
        y = heading(g, x, y, w, "Output", 0);
        ui_clip_push(g, x, y, w, h - y);
        int first = line_count > rows ? line_count - rows : 0;
        if (line_count - first > LINES) first = line_count - LINES;
        for (int i = first; i < line_count; ++i, y += 17) ui_text(g, K.small, x, y, K.dim, lines[i % LINES]);
        ui_clip_pop(g);
    }
}

static void view(ui_app *app, ui_gfx *g, float w, float h) {
    static double average;
    static unsigned since;
    if (!gpu) {
        kit_label(g, K.body, (ui_rect){ 0, 0, w, h }, 1, K.dim, "This view needs a GPU that runs custom shaders.");
        return;
    }
    /* About a megapixel is traced however large the window is. */
    float shrink = fminf(1, sqrtf(1.0e6f / (w * h)));
    uint32_t tw = (uint32_t)(w * shrink), th = (uint32_t)(h * shrink);
    if (tw != rays.width || th != rays.height) {
        if (tracer_resize(&rays, tw, th, rays.fraction > 0 ? rays.fraction : 0.5)) { gpu = 0; return; }
        rays.world.primed = 0;
    }
    ui_rect area = { 0, 0, w, h };
    if (ui_inside(app, area)) {
        if (app->mouse_pressed) { app->active = 50; drag_x = (float)app->mouse_x; drag_y = (float)app->mouse_y; }
        if (app->wheel) camera.distance *= pow(0.92, app->wheel);
    }
    if (app->active == 50 && app->mouse_down) {
        camera.yaw -= ((float)app->mouse_x - drag_x) * 0.006;
        camera.pitch += ((float)app->mouse_y - drag_y) * 0.005;
        drag_x = (float)app->mouse_x;
        drag_y = (float)app->mouse_y;
    }
    camera.pitch = kit_clampf((float)camera.pitch, 0.06f, 1.45f);
    camera.distance = kit_clampf((float)camera.distance, 0.9f, 4.5f);

    arm_state shown = arm;
    if (!have_arm) {
        /* Before the driver says anything: parked. */
        memset(&shown, 0, sizeof(shown));
        arm_solve(0.46, 0, 0.36, shown.position);
        for (int i = 0; i < ARM_BLOCKS; ++i) shown.block[i][2] = -1;
    }
    float *envelope = rays.world.u[SCENE_ENVELOPE], old[4];
    memcpy(old, envelope, sizeof(old));
    int red = emuru_time_us() - touched_us < 600000;
    if (agent.publishes && active())
        scene_put(envelope, agent.min[ARM_YAW], agent.max[ARM_YAW], red ? 2 : 1, ARM_UPPER + ARM_FORE + 0.05);
    else scene_put(envelope, 0, 0, 0, 0);
    int moved = scene_pose(&rays.world, &shown);
    moved |= scene_look(&rays.world, &camera, 0.56 * fmax(1, 1.3 * (double)h / w), (double)w / h);
    /* After ~600 still frames the average no longer changes visibly. */
    if (moved || rays.still < 600 || memcmp(old, envelope, sizeof(old))) {
        /* Hold the frame rate by tracing fewer pixels, not by stuttering.
         * Before the frame: a resize leaves the picture blank until it. */
        if (++since > 45 && rays.still < 8) {
            double next = average > 45 ? rays.fraction * 0.8 : average < 19 ? rays.fraction * 1.2 : rays.fraction;
            next = next < 0.3 ? 0.3 : next > 0.75 ? 0.75 : next;
            if (next != rays.fraction) tracer_resize(&rays, rays.width, rays.height, next);
            since = 0;
        }
        if (tracer_frame(&rays, moved)) { gpu = 0; return; }
        average = average ? average * 0.95 + (double)app->frame_us / 1000 * 0.05 : (double)app->frame_us / 1000;
        frame_ms = average;
    }
    ui_image(g, rays.out.handle, (float)tw, (float)th, (ui_rect){ 0, 0, (float)tw, (float)th }, area, UI_WHITE);
}

static void draw(ui_app *app, ui_gfx *g) {
    float w = (float)app->width, h = (float)app->height, side = w > 760 ? PANEL : 0;
    read_arm();
    if (commanding && !app->mouse_down) { emuru_topic_release(&command); commanding = 0; }
    ui_fill(g, 0, 0, w, h, K.bg);
    view(app, g, w - side, h);
    if (side) {
        ui_fill(g, w - side, 0, 1, h, K.text);
        panel(app, g, w - side + 18, side - 36, h);
    }
}

int main(int argc, char **argv) {
    ui_app app;
    if (ui_app_init(&app, "Workcell", 1240, 780, 420, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    gpu = !tracer_init(&rays);
    if (!gpu) emuru_log("cell: no path tracing on this GPU");
    app.draw = draw;
    app.poll = poll;
    app.poll_interval_us = 50000;
    app.animating = 1;
    for (int i = 1; i < argc; ++i) if (!strcmp(argv[i], "--start")) run("/system/bin/armd", "armd", EMURU_GRANT_TOPICS);
    ui_app_run(&app);
    return 0;
}
