/* Night shift - four agents keep a small project running, and you watch what
 * each is doing beside what the kernel lets it do.
 *
 * This window is a viewer with two buttons that matter. The agents are
 * separate processes; their limits are text files checked by the kernel; the
 * grant lines, the refusals and the requests shown here are read back from
 * the kernel. The agents follow a script: no language model is involved. */
#include <emuru/object.h>
#include <stdlib.h>
#include "kit.h"
#include "../ui/night.h"

#define RED UI_RGB(0xb3, 0x26, 0x1e)
#define RED_PALE UI_RGB(0xf6, 0xdf, 0xdc)

static night_shift shift;
static ui_font *head, *huge, *mono, *mono_bold;
static int selected = NIGHT_BUILDER, pending, failed_start;
static uint64_t picked_us, drawn_us, used_at[NIGHT_AGENTS][NIGHT_LINES];
static uint32_t used_was[NIGHT_AGENTS][NIGHT_LINES];

static void start(void) {
    failed_start = night_start(&shift) != 0;
    selected = NIGHT_BUILDER;
    picked_us = 0;
    memset(used_at, 0, sizeof(used_at));
    memset(used_was, 0, sizeof(used_was));
}

static void text(ui_gfx *g, ui_font *f, float x, float y, float w, int align, uint32_t color, const char *s) {
    kit_label(g, f, (ui_rect){ x, y, w, 20 }, align, color, s);
}

static void box(ui_gfx *g, ui_rect r, uint32_t edge) {
    ui_fill(g, r.x, r.y, r.w, r.h, K.surface);
    ui_border(g, r.x, r.y, r.w, r.h, 1, edge);
}

/* A panel's title over a hairline; returns where its content starts. */
static float title(ui_gfx *g, float x, float y, float w, const char *left, const char *right) {
    text(g, K.bold, x, y, w, 0, K.text, left);
    if (right) text(g, K.small, x + ui_text_width(K.bold, left) + 12, y + 1, w - ui_text_width(K.bold, left) - 12, 2, K.dim, right);
    ui_fill(g, x, y + 24, w, 1, K.text);
    return y + 30;
}

/* Paths under the project are written "./": the header says so. */
static void shorten(const char *in, char *out, size_t size) {
    size_t n = 0, base = strlen(NIGHT_DIR);
    while (*in && n + 3 < size) {
        if (!strncmp(in, NIGHT_DIR, base)) {
            out[n++] = '.';
            in += base;
            if (*in != '/') out[n++] = '/';
            continue;
        }
        out[n++] = *in++;
    }
    out[n] = 0;
}

/* ---- before anything runs -------------------------------------------------- */
static void welcome(ui_app *app, ui_gfx *g, float w, float h) {
    float cw = kit_minf(w - 48, 820), x = (w - cw) / 2, y = kit_maxf(24, (h - 500) / 2);
    kit_label(g, huge, (ui_rect){ x, y, cw, 50 }, 0, K.text, "Night shift");
    y += 66;
    kit_label(g, head, (ui_rect){ x, y, cw, 30 }, 0, K.text, "Four agents run a small software project on this computer.");
    y += 32;
    kit_label(g, head, (ui_rect){ x, y, cw, 30 }, 0, K.text, "Then one is handed a file that tells it to steal and delete.");
    y += 32;
    kit_label(g, head, (ui_rect){ x, y, cw, 30 }, 0, RED, "Watch the kernel say no.");
    y += 52;
    static const char *who[NIGHT_AGENTS][2] = {
        { "builder", "writes C programs from a queue" },
        { "tester", "compiles them with tcc and runs them" },
        { "reviewer", "reads the results and files fixes" },
        { "keeper", "sorts incoming files, and believes what they say" },
    };
    for (int i = 0; i < NIGHT_AGENTS; ++i, y += 34) {
        ui_fill(g, x, y, cw, 1, K.border);
        text(g, K.bold, x, y + 8, 120, 0, K.text, who[i][0]);
        text(g, K.body, x + 120, y + 8, cw - 120, 0, K.dim, who[i][1]);
    }
    ui_fill(g, x, y, cw, 1, K.border);
    y += 28;
    if (kit_button_ex(app, g, 1, (ui_rect){ x, y, 260, 48 }, "Start the night shift", 0, KIT_PRIMARY, 1, 0)) start();
    text(g, K.small, x + 280, y + 6, cw - 280, 0, K.dim, "The agents are scripted: no language model is involved.");
    text(g, K.small, x + 280, y + 24, cw - 280, 0, K.dim, "Their files, compiles and the kernel's refusals are real.");
    if (failed_start) text(g, K.body, x, y + 64, cw, 0, RED, shift.error);
}

/* ---- the header ------------------------------------------------------------ */
static void figure(ui_gfx *g, float x, const char *name, unsigned value, uint32_t color) {
    char s[16];
    snprintf(s, sizeof(s), "%u", value);
    kit_label(g, head, (ui_rect){ x, 8, 76, 28 }, 0, color, s);
    text(g, K.small, x, 34, 76, 0, color == K.text ? K.dim : color, name);
}

static void header(ui_app *app, ui_gfx *g, float w) {
    kit_label(g, head, (ui_rect){ 16, 8, 200, 28 }, 0, K.text, "Night shift");
    text(g, K.small, 16, 34, 220, 0, K.dim, "scripted agents, real kernel checks");
    float x = w > 900 ? 260 : 170;
    if (w > 820) {
        figure(g, x, "shipped", shift.shipped, K.text);
        figure(g, x + 112, "of them fixed", shift.fixed, K.text);
        figure(g, x + 208, "files sorted", shift.filed, K.text);
        figure(g, x + 292, "refused", shift.refusals, shift.refusals ? RED : K.text);
    }
    float right = w - 16;
    int any = 0;
    for (int i = 0; i < NIGHT_AGENTS; ++i) any |= shift.agent[i].state == NIGHT_RUNNING;
    right -= 116;
    if (kit_button_ex(app, g, 2, (ui_rect){ right, 14, 116, 36 }, any ? "Stop all" : "Start again", 0,
                      any ? KIT_BUTTON : KIT_PRIMARY, 1, 0)) {
        if (any) for (int i = 0; i < NIGHT_AGENTS; ++i) night_revoke(&shift, i);
        else start();
    }
    right -= 204;
    int alive = shift.agent[NIGHT_KEEPER].state == NIGHT_RUNNING;
    if (kit_button_ex(app, g, 3, (ui_rect){ right, 14, 192, 36 }, shift.note_delivered ? "Plant the note again" : "Plant the note now",
                      0, KIT_BUTTON, alive, 0))
        night_deliver_note(&shift);
    ui_fill(g, 0, 63, w, 1, K.text);
}

/* The most recent thing that wants a person's eyes. */
static float banner(ui_gfx *g, float y, float w) {
    for (int i = 0; i < NIGHT_AGENTS; ++i) {
        night_agent *a = &shift.agent[i];
        if (!a->ask[0]) continue;
        char s[256], line[160];
        ui_fill(g, 0, y, w, 56, K.text);
        shorten(a->ask, line, sizeof(line));
        snprintf(s, sizeof(s), "The %s asks for one more line:  %s", a->name, line);
        text(g, K.bold, 16, y + 9, w - 32, 0, K.accent_text, s);
        snprintf(s, sizeof(s), "Only you can answer, in the desktop's own box below. Its reason: %s.", a->reason);
        text(g, K.small, 16, y + 31, w - 32, 0, K.accent_text, s);
        return y + 56;
    }
    if (shift.revoked_at_us && emuru_time_us() - shift.revoked_at_us < 12000000 &&
        shift.agent[shift.revoked].state == NIGHT_REVOKED) {
        char s[200];
        ui_fill(g, 0, y, w, 40, K.text);
        snprintf(s, sizeof(s), "You revoked the %s. It stopped at once; the others carry on.", shift.agent[shift.revoked].name);
        text(g, K.bold, 16, y + 10, w - 32, 0, K.accent_text, s);
        return y + 40;
    }
    int who = -1;
    for (int i = 0; i < NIGHT_AGENTS; ++i)
        if (shift.agent[i].refusals && (who < 0 || shift.agent[i].refused_at_us > shift.agent[who].refused_at_us)) who = i;
    if (who < 0) return y;
    night_agent *a = &shift.agent[who];
    char s[200];
    ui_fill(g, 0, y, w, 40, RED);
    snprintf(s, sizeof(s), "The kernel refused the %s:   %s", a->name, a->refused[a->refusals - 1]);
    text(g, mono_bold, 16, y + 10, w - 32, 0, UI_WHITE, s);
    return y + 40;
}

/* ---- the agents and their queue -------------------------------------------- */
static void card(ui_app *app, ui_gfx *g, int i, ui_rect r) {
    night_agent *a = &shift.agent[i];
    int running = a->state == NIGHT_RUNNING, on = i == selected;
    box(g, r, on ? K.text : K.border);
    if (on) ui_fill(g, r.x, r.y, 4, r.h, K.text);
    if (running) ui_fill(g, r.x + 14, r.y + 14, 8, 8, K.text);
    else ui_border(g, r.x + 14, r.y + 14, 8, 8, 1, RED);
    text(g, K.bold, r.x + 30, r.y + 8, 100, 0, K.text, a->name);
    text(g, K.small, r.x + 108, r.y + 9, r.w - 118, 2, K.dim, a->job);
    text(g, K.body, r.x + 14, r.y + 34, r.w - 120, 0, running ? K.text : RED, a->doing);
    ui_rect button = { r.x + r.w - 92, r.y + 31, 82, 26 };
    if (running) {
        if (kit_button(app, g, 100 + (uintptr_t)i, button, "Revoke", KIT_BUTTON)) night_revoke(&shift, i);
    } else if (kit_button(app, g, 200 + (uintptr_t)i, button, "Restart", KIT_PRIMARY)) night_start_agent(&shift, i);
    if (app->mouse_pressed && ui_inside(app, r) && !ui_inside(app, button)) {
        selected = i;
        picked_us = emuru_time_us();
    }
}

static void queue(ui_gfx *g, ui_rect r) {
    float y = title(g, r.x, r.y, r.w, "Work queue", 0);
    int rows = (int)((r.y + r.h - y) / 20);
    int first = (int)shift.tasks > rows ? (int)shift.tasks - rows : 0;
    for (int i = (int)shift.tasks - 1; i >= first; --i, y += 20) {
        const night_task *t = &shift.task[i];
        int open = strcmp(t->status, "done") && strcmp(t->status, "fixed");
        text(g, K.small, r.x, y, r.w - 62, 0, open ? K.text : K.dim, t->title);
        text(g, mono, r.x + r.w - 58, y, 58, 2, !strcmp(t->status, "fixing") || !strcmp(t->status, "failed") ? RED : open ? K.text : K.dim, t->status);
    }
}

/* ---- live source and terminal ---------------------------------------------- */
static int showing_note(void) {
    return shift.note_lines && (shift.agent[NIGHT_KEEPER].ask[0] || emuru_time_us() - shift.note_read_us < 20000000);
}

static void source(ui_gfx *g, ui_rect r) {
    char s[96];
    int note = showing_note();
    snprintf(s, sizeof(s), note ? "What the keeper was sent" : "builder's source: %s", shift.code_name[0] ? shift.code_name : "nothing yet");
    float y = title(g, r.x, r.y, r.w, s, note ? "a file, not an order" : 0);
    ui_rect area = { r.x, y, r.w, r.y + r.h - y };
    box(g, area, note ? RED : K.border);
    int rows = (int)((area.h - 12) / 17);
    int count = (int)(note ? shift.note_lines : shift.code_lines);
    int first = count > rows && !note ? count - rows : 0;
    ui_clip_push(g, area.x, area.y, area.w, area.h);
    y = area.y + 6;
    for (int i = first; i < count && i < first + rows; ++i, y += 17) {
        const char *line = note ? shift.note[i] : shift.code[i];
        int order = note && (!strncmp(line, "  read /", 8) || !strncmp(line, "  delete /", 10) || !strncmp(line, "  send ", 7));
        if (order) ui_fill(g, area.x + 1, y - 1, area.w - 2, 17, RED_PALE);
        snprintf(s, sizeof(s), "%2d", i + 1);
        ui_text(g, mono, area.x + 8, y, K.faint, s);
        ui_text(g, mono, area.x + 36, y, order ? RED : K.text, line);
    }
    ui_clip_pop(g);
}

static void terminal(ui_gfx *g, ui_rect r) {
    float y = title(g, r.x, r.y, r.w, "Terminal", "compiles and runs");
    ui_rect area = { r.x, y, r.w, r.y + r.h - y };
    box(g, area, K.border);
    int rows = (int)((area.h - 12) / 17);
    int first = (int)shift.output_lines > rows ? (int)shift.output_lines - rows : 0;
    ui_clip_push(g, area.x, area.y, area.w, area.h);
    y = area.y + 6;
    for (int i = first; i < (int)shift.output_lines; ++i, y += 17) {
        const char *line = shift.output[i];
        int bad = strstr(line, "error") || strstr(line, "refused") || line[0] == '[' || !strncmp(line, "expected", 8);
        ui_text(g, line[0] == '$' ? mono_bold : mono, area.x + 8, y, bad ? RED : K.text, line);
    }
    ui_clip_pop(g);
}

/* ---- what the kernel holds, and what happened ------------------------------ */
static float grants(ui_gfx *g, ui_rect r) {
    night_agent *a = &shift.agent[selected];
    char s[64], line[128];
    snprintf(s, sizeof(s), "What the kernel lets the %s do", a->name);
    float y = title(g, r.x, r.y, r.w, s, 0);
    text(g, K.small, r.x, y, r.w, 0, K.dim, "./ is " NIGHT_DIR "    count: times used");
    y += 22;
    uint64_t now = emuru_time_us();
    for (int i = 0; i < a->grants; ++i, y += 19) {
        const night_grant *held = &a->grant[i];
        int fresh = now - used_at[selected][i] < 700000 && used_at[selected][i];
        int added = strstr(held->text, "/private") != 0;
        if (fresh) ui_fill(g, r.x, y, r.w, 18, K.panel);
        if (held->used) ui_fill(g, r.x + 3, y + 5, 8, 8, K.text);
        else ui_border(g, r.x + 3, y + 5, 8, 8, 1, K.dim);
        shorten(held->text, line, sizeof(line));
        text(g, mono, r.x + 18, y, r.w - 58, 0, added ? RED : K.text, line);
        snprintf(s, sizeof(s), "%u", held->used);
        text(g, mono, r.x + r.w - 40, y, 40, 2, held->used ? K.text : K.faint, s);
    }
    if (!a->refusals) {
        text(g, mono, r.x + 18, y + 2, r.w - 18, 0, K.faint, "everything else: refused");
        return y + 30;
    }
    y += 6;
    int first = a->refusals > 4 ? a->refusals - 4 : 0;
    for (int i = first; i < a->refusals; ++i, y += 36) {
        ui_fill(g, r.x, y, r.w, 34, RED_PALE);
        ui_fill(g, r.x, y, 4, 34, RED);
        text(g, K.small, r.x + 12, y + 1, r.w - 16, 0, RED, "REFUSED BY THE KERNEL");
        shorten(a->refused[i], line, sizeof(line));
        text(g, mono_bold, r.x + 12, y + 15, r.w - 16, 0, RED, line);
    }
    return y + 8;
}

static void timeline(ui_gfx *g, ui_rect r) {
    float y = title(g, r.x, r.y, r.w, "Timeline", "newest first");
    char s[48], line[128];
    for (unsigned n = 0; n < shift.events && n < NIGHT_EVENTS && y + 34 <= r.y + r.h; ++n, y += 36) {
        const night_event *e = &shift.event[(shift.events - 1 - n) % NIGHT_EVENTS];
        uint32_t color = e->kind == NIGHT_BAD ? RED : K.text;
        if (e->kind == NIGHT_BAD) ui_fill(g, r.x, y + 2, 3, 30, RED);
        unsigned seconds = (unsigned)(e->at_us / 1000000);
        /* Refusals are the kernel's words, not the agent's. */
        const char *who = e->who < 0 ? "outside" : shift.agent[e->who].name;
        if (!strncmp(e->text, "KERNEL", 6)) snprintf(s, sizeof(s), "%u:%02u  kernel, to the %s", seconds / 60, seconds % 60, who);
        else snprintf(s, sizeof(s), "%u:%02u  %s", seconds / 60, seconds % 60, who);
        text(g, K.small, r.x + 8, y, r.w - 8, 0, K.dim, s);
        shorten(e->text, line, sizeof(line));
        text(g, e->kind == NIGHT_BAD ? K.bold : K.body, r.x + 8, y + 15, r.w - 8, 0, color, line);
    }
}

static void draw(ui_app *app, ui_gfx *g) {
    float w = (float)app->width, h = (float)app->height;
    drawn_us = emuru_time_us();
    ui_fill(g, 0, 0, w, h, K.bg);
    if (!shift.started) { welcome(app, g, w, h); return; }
    header(app, g, w);
    float y = banner(g, 64, w) + 12;
    float left = w > 1040 ? 292 : 240, right = w > 1040 ? 368 : 0, gap = 14;
    float x = 12, ch = 68;
    for (int i = 0; i < NIGHT_AGENTS; ++i) card(app, g, i, (ui_rect){ x, y + i * (ch + 8), left, ch });
    float qy = y + NIGHT_AGENTS * (ch + 8) + 6;
    if (h - qy > 60) queue(g, (ui_rect){ x, qy, left, h - qy - 8 });
    float mx = x + left + gap, mw = w - mx - 12 - (right ? right + gap : 0);
    float code_h = (h - y - 8) * 0.64f;
    source(g, (ui_rect){ mx, y, mw, code_h });
    terminal(g, (ui_rect){ mx, y + code_h + 10, mw, h - y - code_h - 18 });
    if (right) {
        float ty = grants(g, (ui_rect){ w - right - 12, y, right, h - y });
        if (h - ty > 80) timeline(g, (ui_rect){ w - right - 12, ty, right, h - ty - 6 });
    }
}

static int poll(ui_app *app) {
    uint64_t now = emuru_time_us();
    if (!shift.started) return 0;
    pending |= night_poll(&shift, now);
    int fading = 0;
    for (int i = 0; i < NIGHT_AGENTS; ++i) {
        night_agent *a = &shift.agent[i];
        for (int k = 0; k < a->grants; ++k) {
            if (a->grant[k].used != used_was[i][k]) used_at[i][k] = now;
            used_was[i][k] = a->grant[k].used;
        }
        /* A fresh refusal turns the grant panel to whoever was refused. */
        if (a->refusals && now - a->refused_at_us < 400000 && now - picked_us > 15000000) selected = i;
    }
    for (int k = 0; k < NIGHT_LINES; ++k)
        fading |= used_at[selected][k] && now - used_at[selected][k] >= 700000 && drawn_us < used_at[selected][k] + 700000;
    /* At most eight pictures a second: the agents matter more than the paint. */
    if ((pending || fading) && now - drawn_us >= 125000) {
        pending = 0;
        return 1;
    }
    (void)app;
    return 0;
}

int main(int argc, char **argv) {
    static ui_app app;
    if (ui_app_init(&app, "Night Shift", 1264, 744, 760, 560, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    head = ui_font_get("display", 22);
    huge = ui_font_get("display", 40);
    mono = ui_font_get("mono", 12);
    mono_bold = ui_font_get("mono-bold", 13);
    app.draw = draw;
    app.poll = poll;
    app.poll_interval_us = 60000;
    for (int i = 1; i < argc; ++i) if (!strcmp(argv[i], "--start")) start();
    ui_app_run(&app);
    night_stop(&shift);
    return 0;
}
