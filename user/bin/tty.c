/* tty - the text session Emuru boots into.
 *
 * A compositor with one window: the terminal (the one shell, sh), full
 * screen, no chrome. init starts it at boot and whenever a desktop is
 * stopped; from the prompt `desktop RICE` asks init for a desktop, and in any
 * desktop Ctrl+Shift+F12 or `desktop stop` comes back here. If the terminal
 * exits, a new one starts, so the machine never loses its prompt.
 *
 * It holds the session capabilities init delegates to a desktop and hands the
 * terminal exactly the grants its manifest declares (desk_launch).
 */
#include <stdio.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include <emuru/window.h>
#include "../ui/ui.h"
#include "../ui/desk.h"

static struct {
    rl_image display;
    uint32_t width, height;
    ui_gfx g;
    emuru_window window;         /* the terminal's window, 0 while none */
    emuru_window_info info;
    uint64_t pid;                /* the terminal process, 0 while none */
    uint64_t launched_us;
    int mouse_x, mouse_y, dirty;
} t;

static void launch_terminal(void) {
    static desk_app apps[DESK_MAX_APPS];
    int count = desk_apps_load(apps, DESK_MAX_APPS);
    t.launched_us = emuru_time_us();
    for (int i = 0; i < count; ++i) {
        if (strcmp(apps[i].command, "terminal")) continue;
        emuru_process process;
        long r = desk_launch(&apps[i], "", &process);
        emuru_log("tty: terminal -> %ld", r);
        if (r < 0) return;
        t.pid = process.pid;
        emuru_object_close(process.output.token);
        if (process.control) emuru_object_close(process.control);
        return;
    }
    emuru_log("tty: no terminal app installed");
}

/* Restarts the terminal once it has left the process list. */
static void watch_terminal(void) {
    if (t.pid) {
        static emuru_process_info list[64];
        long n = emuru_system_processes(list, 64);
        if (n < 0) return;
        for (long i = 0; i < n; ++i) if (list[i].pid == t.pid) return;
        emuru_process_wait(t.pid);
        emuru_process_reap(t.pid);
        t.pid = 0;
    }
    if (emuru_time_us() - t.launched_us > 1000000) launch_terminal();
}

static void sync_window(void) {
    static emuru_window_info infos[8];
    int n = emuru_compositor_list(infos, 8);
    if (n < 0) return;
    int found = -1;
    for (int i = 0; i < n; ++i) if (infos[i].window == t.window) found = i;
    if (found < 0 && n > 0) {
        /* A new terminal: give it the whole screen and the focus. */
        found = 0;
        t.window = infos[0].window;
        emuru_compositor_configure(t.window, t.width, t.height, 1);
        emuru_event e;
        memset(&e, 0, sizeof(e));
        e.kind = EMURU_EVENT_FOCUS;
        e.value = 1;
        emuru_compositor_post(t.window, &e);
    }
    if (found < 0) { t.window = 0; return; }
    if (infos[found].serial != t.info.serial) t.dirty = 1;
    t.info = infos[found];
}

static void render(void) {
    ui_gfx *g = &t.g;
    ui_gfx_begin(g, t.display, t.width, t.height, 1, 0xff0b0f16u);
    const emuru_window_info *w = &t.info;
    if (t.window && w->image && w->content_width && w->content_height) {
        float cw = (float)(w->content_width < t.width ? w->content_width : t.width);
        float ch = (float)(w->content_height < t.height ? w->content_height : t.height);
        float iw = (float)(w->image_width ? w->image_width : w->content_width);
        float ih = (float)(w->image_height ? w->image_height : w->content_height);
        ui_image(g, w->image, iw, ih, (ui_rect){ 0, 0, cw, ch }, (ui_rect){ 0, 0, cw, ch }, 0xffffffff);
    }
    ui_gfx_end(g);
    rl_display_present();
}

static void post(uint32_t kind, uint32_t code, int value, uint32_t modifiers) {
    if (!t.window) return;
    emuru_event e;
    memset(&e, 0, sizeof(e));
    e.kind = kind;
    e.code = code;
    e.value = value;
    e.modifiers = modifiers;
    e.x = t.mouse_x;
    e.y = t.mouse_y;
    if (kind == EMURU_EVENT_KEY && value) {
        e.text = emuru_key_text(code, modifiers);
        if (code == EMURU_KEY_ENTER || code == EMURU_KEY_KPENTER) e.text = '\n';
        if (code == EMURU_KEY_TAB) e.text = '\t';
    }
    emuru_compositor_post(t.window, &e);
}

int main(void) {
    rl_device_info info;
    if (rl_query(&info) || info.backend == RL_BACKEND_NONE) { printf("tty: no Rayleigh device\n"); return 1; }
    int acquired = 0;
    for (int attempt = 0; attempt < 60 && !acquired; ++attempt) {
        if (!rl_display_acquire(&t.display, &t.width, &t.height) && !emuru_compositor_claim()) acquired = 1;
        else emuru_sleep_us(100000);
    }
    if (!acquired) { printf("tty: display busy\n"); return 1; }
    ui_gfx_init(&t.g);
    printf("EMURU: tty online %ux%u\n", t.width, t.height);
    launch_terminal();
    uint64_t last_watch = 0, last_paint = 0;
    t.dirty = 1;
    for (;;) {
        emuru_input_event events[64];
        int n = emuru_compositor_wait_input(events, 64, t.dirty ? 4000 : 30000);
        for (int i = 0; i < n; ++i) {
            emuru_input_event *e = &events[i];
            switch (e->kind) {
            case EMURU_INPUT_KEY: post(EMURU_EVENT_KEY, e->code, e->value, e->modifiers); break;
            case EMURU_INPUT_POINTER: t.mouse_x = e->x; t.mouse_y = e->y; post(EMURU_EVENT_MOTION, 0, 0, e->modifiers); break;
            case EMURU_INPUT_BUTTON: t.mouse_x = e->x; t.mouse_y = e->y; post(EMURU_EVENT_BUTTON, e->code, e->value, e->modifiers); break;
            case EMURU_INPUT_WHEEL: post(EMURU_EVENT_WHEEL, 0, e->value, e->modifiers); break;
            }
        }
        sync_window();
        uint64_t now = emuru_time_us();
        if (now - last_watch > 500000) { last_watch = now; watch_terminal(); }
        if (t.dirty && now - last_paint >= 15000) {
            last_paint = now;
            t.dirty = 0;
            render();
        }
    }
}
