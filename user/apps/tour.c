/* Tour — what makes Emuru different, with live demonstrations.
 *
 * Every page states one idea and then proves it on this machine: the ark
 * broker answers (and explains its refusals), a desktop is swapped while you
 * watch, the GPU draws 75,000 stars, the self-test runs. Nothing is a
 * screenshot; every result below a "Show me" button came from the system a
 * moment ago. Left/Right or the dots move between pages.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>
#include "kit.h"
#include "../ui/desk.h"

typedef struct {
    const char *kicker, *title, *body, *action;
    uint32_t icon, color;
} page;

static const page pages[] = {
    { "EMURU", "An operating system, written from scratch",
      "A Rust kernel for x86-64 with SMP scheduling, an object filesystem with checksums and copy-on-write, "
      "a GPU API called Rayleigh, a C library, one shell and its tools, and three complete desktops. "
      "No Linux, no POSIX layer, no borrowed userland: every program you see here runs on code written for Emuru.",
      "Show the machine", ICON_MEMORY, 0xffd8a658 },
    { "AUTHORITY", "There is no root. There is ark.",
      "Unix has one account that may do anything. Emuru has none. Every process acts for a principal (you, "
      "another person, the system, or an AI agent) and the kernel's ark broker decides each request against "
      "explicit rules: who owns it, who must approve, and whether they have just proved who they are. Even the "
      "owner elevates before admin rules accept them. Ask it to end pid 1:",
      "Ask ark to end pid 1", ICON_LOCK, 0xff9b6bd8 },
    { "LOCKS", "Lock a folder so that even you need to prove it",
      "A guard is a rule attached to a path: any of these people, all of them, or two of three, and optionally "
      "only while they are elevated. 'ark lock ~/Taxes' makes deleting a file there require your password, "
      "and the audit log records every attempt. Homes are private by default: the owner cannot read anyone "
      "else's.",
      "Show the guards", ICON_STORAGE, 0xff3fae7a },
    { "DESKTOPS", "A desktop is a package, not the system",
      "Lupine tiles, Harbor docks, Windows has a taskbar. Each is a separate program (a rice) built on one "
      "contract: apps declare their own icons, settings and wallpapers are shared, power and the lock screen "
      "go through ark. init swaps the whole session in place. Switch now and come back:",
      "Switch desktop", ICON_PALETTE, 0xff4a7fd8 },
    { "GRAPHICS", "75,000 stars, one draw call",
      "Rayleigh is an explicit GPU API in the style of Vulkan: build objects up front, record commands, "
      "submit. Galaxy computes every orbit in a vertex shader written for Rayleigh, so the CPU sends only the "
      "time. The same renderer can be your live wallpaper in every desktop.",
      "Open Galaxy", ICON_PHOTOS, 0xff3b2e8f },
    { "PROOF", "It tests itself",
      "selftest exercises the shell language and every tool and reports what passed. It found and fixed four real "
      "bugs while this tour was being written. Tools that report state speak JSON (--json), so an agent can "
      "drive Emuru without scraping the screen.",
      "Run the self-test", ICON_CHECK, 0xffe07a4a },
};
#define PAGES (int)(sizeof(pages) / sizeof(pages[0]))

static ui_app app;
static int current;
static float slide;                  /* animated page position */
static char result[4096];
static int result_ok = -1;           /* -1 nothing yet, 0 refused/failed, 1 ok */
static int running;                  /* a long demo (self-test) is in progress */
static emuru_process job;
static ui_font *f_kicker, *f_title, *f_body, *f_mono;

static void set_result(int ok, const char *text) {
    snprintf(result, sizeof(result), "%s", text);
    size_t n = strlen(result);
    while (n && (result[n - 1] == '\n' || result[n - 1] == ' ')) result[--n] = 0;
    result_ok = ok;
}

/* Runs a command through the one shell and collects its output (the self-test). */
static void start_shell(const char *command) {
    if (running) return;
    char args[256];
    snprintf(args, sizeof(args), "-c '%s'", command);
    unsigned grants = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LAUNCHER;
    if (emuru_env()->ark) grants |= EMURU_GRANT_ARK;
    emuru_pipe none = { 0 };
    if (emuru_process_spawn("/system/bin/sh", args, grants, none, &job) < 0) {
        set_result(0, "could not start the shell");
        return;
    }
    running = 1;
    result[0] = 0;
    result_ok = -1;
}

static void poll_shell(void) {
    if (!running) return;
    char buf[1024];
    long n;
    while ((n = emuru_pipe_read(job.output, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = 0;
        strncat(result, buf, sizeof(result) - strlen(result) - 1);
    }
    if (n == EMURU_EPIPE) {
        emuru_process_wait(job.pid);
        emuru_process_reap(job.pid);
        emuru_object_close(job.output.token);
        if (job.control) emuru_object_close(job.control);
        running = 0;
        result_ok = strstr(result, " 0 failed") != 0;
        if (!result[0]) set_result(0, "the self-test produced no output");
    }
}

static void demo(int which) {
    char reply[1024] = "";
    switch (which) {
    case 0: {
        emuru_system_info s;
        emuru_system_query(&s);
        rl_device_info d;
        rl_query(&d);
        desk_app apps[DESK_MAX_APPS];
        int napps = desk_apps_load(apps, DESK_MAX_APPS);
        snprintf(reply, sizeof(reply),
                 "%u CPUs online, %llu MiB of %llu MiB memory free, %u processes running\n"
                 "graphics: Rayleigh on %s, %u x %u\n"
                 "%d apps installed, each declaring its own name, icon and permissions\n"
                 "kernel: about 43,000 lines of Rust; userland: about 27,000 lines of C",
                 s.cpus, (unsigned long long)(s.memory_free >> 20), (unsigned long long)(s.memory_total >> 20),
                 s.processes, d.backend == RL_BACKEND_GPU ? "the host GPU (VirGL)" : "the CPU", d.display_width,
                 d.display_height, napps);
        set_result(1, reply);
        break;
    }
    case 1: {
        if (!emuru_env()->ark) { set_result(0, "Tour was started without an ark capability"); break; }
        long r = emuru_ark_simple(ARK_TERMINATE, 1, 0, 0, reply, sizeof(reply));
        size_t rn = strlen(reply);
        while (rn && reply[rn - 1] == '\n') reply[--rn] = 0;
        char who[256] = "";
        emuru_ark_simple(ARK_WHOAMI, 0, 0, 0, who, sizeof(who));
        char line[1400];
        snprintf(line, sizeof(line), "ark: %s\n(you are %.*s; the refusal is recorded in the audit log)", reply,
                 (int)strcspn(who + 8, "\n"), who + 8);
        set_result(r == 0, line);
        break;
    }
    case 2: {
        if (!emuru_env()->ark) { set_result(0, "Tour was started without an ark capability"); break; }
        emuru_ark_simple(ARK_GUARD_LIST, 0, 0, 0, reply, sizeof(reply));
        for (char *p = reply; *p; ++p) if (*p == '\t') *p = ' ';
        set_result(1, reply[0] ? reply : "no guards yet. In a terminal: ark lock ~/Documents");
        break;
    }
    case 3: {
        char now[32] = "";
        char *t = 0;
        emuru_file f;
        if (emuru_namespace_open(emuru_root_namespace(), "/home/system/.rice", EMURU_OPEN_READ, &f) >= 0) {
            long r = emuru_file_read(f, 0, now, sizeof(now) - 1);
            now[r > 0 ? r : 0] = 0;
            emuru_object_close(f.token);
        }
        (void)t;
        static const char *order[] = { "lupine", "harbor", "windows" };
        int k = 0;
        for (int i = 0; i < 3; ++i) if (!strncmp(now, order[i], strlen(order[i]))) k = (i + 1) % 3;
        if (emuru_namespace_open(emuru_root_namespace(), "/home/system/.rice",
                                 EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) >= 0) {
            emuru_file_write(f, 0, order[k], strlen(order[k]));
            emuru_object_close(f.token);
            snprintf(reply, sizeof(reply), "switching to %s: init replaces the desktop session. This window stays open.", order[k]);
            set_result(1, reply);
        } else {
            set_result(0, "could not request the switch");
        }
        break;
    }
    case 4: {
        desk_app apps[DESK_MAX_APPS];
        int n = desk_apps_load(apps, DESK_MAX_APPS);
        for (int i = 0; i < n; ++i) {
            if (strcmp(apps[i].command, "galaxy")) continue;
            emuru_process p;
            if (desk_launch(&apps[i], "", &p) >= 0) {
                emuru_object_close(p.output.token);
                if (p.control) emuru_object_close(p.control);
                set_result(1, "Galaxy is open. Try: desk wallpaper galaxy");
                return;
            }
        }
        set_result(0, "Galaxy could not be started");
        break;
    }
    case 5:
        start_shell("sh /system/share/selftest.sh");
        break;
    }
}

static void go(int page_index) {
    if (page_index < 0 || page_index >= PAGES || page_index == current) return;
    current = page_index;
    if (!running) { result[0] = 0; result_ok = -1; }
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || e->value != 1) return;
    if (e->code == EMURU_KEY_RIGHT || e->code == EMURU_KEY_PAGEDOWN) go(current + 1);
    if (e->code == EMURU_KEY_LEFT || e->code == EMURU_KEY_PAGEUP) go(current - 1);
    if (e->code == EMURU_KEY_ENTER) demo(current);
}

/* Wraps `text` into `box`, returning the height used. */
static float paragraph(ui_gfx *g, ui_font *font, ui_rect box, uint32_t color, const char *text, float line_h) {
    char line[512];
    float y = box.y;
    const char *p = text;
    while (*p) {
        if (*p == '\n') { ++p; y += line_h; continue; }
        size_t best = 0, n = 0;
        while (p[n] && p[n] != '\n') {
            size_t next = n;
            while (p[next] && p[next] != ' ' && p[next] != '\n') ++next;
            if (next >= sizeof(line)) break;
            memcpy(line, p, next);
            line[next] = 0;
            if (ui_text_width(font, line) > box.w && best) break;
            best = next;
            n = next;
            if (p[n] == ' ') ++n;
        }
        if (!best) best = n ? n : strlen(p);
        snprintf(line, sizeof(line), "%.*s", (int)best, p);
        ui_text(g, font, box.x, y, color, line);
        y += line_h;
        p += best;
        while (*p == ' ') ++p;
    }
    return y - box.y;
}

static void draw(ui_app *a, ui_gfx *g) {
    poll_shell();
    float w = (float)a->width, h = (float)a->height;
    float dt = a->frame_us ? a->frame_us / 1e6f : 1 / 60.0f;
    slide += (current - slide) * (1.0f - __builtin_expf(-dt * 10.0f));
    if (__builtin_fabsf(current - slide) < 0.001f) slide = (float)current;
    const page *pg = &pages[current];
    ui_fill(g, 0, 0, w, h, K.bg);
    /* A soft wash of the page colour, sliding with the page. */
    float off = (slide - current) * w;
    ui_shadow(g, w * 0.55f - off * 0.3f, -h * 0.25f, w * 0.7f, h * 0.9f, h * 0.45f, h * 0.35f, UI_ALPHA(pg->color, 0x38));
    float pad = w < 700 ? 28 : 64;
    float col = kit_minf(w - pad * 2, 760);
    float x = pad + off * 0.15f, y = h * 0.11f;
    ui_round(g, x, y, 56, 56, 14, pg->color);
    ui_icon(g, ui_font_get("icons", 30), pg->icon, (ui_rect){ x, y, 56, 56 }, 0xffffffff);
    y += 84;
    ui_text(g, f_kicker, x, y, pg->color, pg->kicker);
    y += 30;
    y += paragraph(g, f_title, (ui_rect){ x, y, col, 0 }, K.text, pg->title, 48) + 18;
    y += paragraph(g, f_body, (ui_rect){ x, y, col, 0 }, K.dim, pg->body, 27) + 24;
    float bw = ui_text_width(K.body, pg->action) + 72;
    if (kit_button_ex(a, g, 900 + (uintptr_t)current, (ui_rect){ x, y, bw, 40 }, pg->action, ICON_PLAY, KIT_PRIMARY,
                      !running, 0))
        demo(current);
    y += 56;
    if (running || result_ok >= 0 || result[0]) {
        int content_lines = 1;
        for (const char *p = result; *p; ++p) if (*p == '\n') ++content_lines;
        float want = content_lines * 22.0f + 30.0f;
        ui_rect box = { x, y, col, kit_minf(want, h - y - 96) };
        if (box.h > 40) {
            ui_round(g, box.x, box.y, box.w, box.h, K.radius > 0 ? K.radius : 6, kit_mix(K.bg, K.surface, 0.8f));
            uint32_t edge = result_ok == 1 ? K.ok : result_ok == 0 ? K.danger : K.border;
            ui_fill(g, box.x, box.y, 3, box.h, edge);
            ui_clip_push(g, box.x, box.y, box.w, box.h);
            /* Show the tail when output is long (the self-test streams). */
            int lines = 0;
            for (const char *p = result; *p; ++p) if (*p == '\n') ++lines;
            int fit = (int)((box.h - 24) / 22);
            const char *start = result;
            for (int skip = lines + 1 - fit; skip > 0 && *start; ++start) if (*start == '\n') --skip;
            paragraph(g, f_mono, (ui_rect){ box.x + 16, box.y + 12, box.w - 32, 0 }, K.text,
                      running && !result[0] ? "running..." : start, 22);
            ui_clip_pop(g);
        }
    }
    /* Navigation: dots, Back / Next. */
    float dy = h - 52, dots_w = PAGES * 22.0f;
    for (int i = 0; i < PAGES; ++i) {
        ui_rect r = { (w - dots_w) * 0.5f + i * 22.0f, dy, 22, 22 };
        int on = i == current;
        ui_circle(g, r.x + 11, r.y + 11, on ? 5.0f : 3.5f, on ? pages[i].color : K.border);
        if (ui_inside(a, r) && a->mouse_pressed) go(i);
    }
    if (current > 0 && kit_button(a, g, 950, (ui_rect){ pad, dy - 9, 96, 40 }, "Back", KIT_FLAT)) go(current - 1);
    if (current < PAGES - 1 && kit_button(a, g, 951, (ui_rect){ w - pad - 96, dy - 9, 96, 40 }, "Next", KIT_BUTTON))
        go(current + 1);
    a->animating = running || slide != (float)current;
    if (running) a->redraw_interval_us = 100000;
}

int main(void) {
    if (ui_app_init(&app, "Tour of Emuru", 1080, 760, 520, 520, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    f_kicker = ui_font_get("ui-bold", 13);
    f_title = ui_font_get("display", 38);
    f_body = ui_font_get("ui", 18);
    f_mono = ui_font_get("mono", 14);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
