#include "ui.h"
#include "desk.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>

static uint32_t round_up(uint32_t v, uint32_t step) { return (v + step - 1) / step * step; }

/* Window content lives in a GPU render target sized with headroom, so most
 * interactive resizes reuse it and only change the attached content size. */
static int ensure_content(ui_app *app) {
    if (app->content.handle && app->width <= app->capacity_width && app->height <= app->capacity_height) {
        emuru_window_attach(app->window, app->content.handle, app->width, app->height);
        return 0;
    }
    uint32_t cw = round_up(app->width + 64, 128), ch = round_up(app->height + 64, 128);
    rl_image_info image;
    if (rl_image_create(cw, ch, RL_FORMAT_BGRA8, RL_USAGE_RENDER | RL_USAGE_SAMPLED, &image)) return -1;
    if (app->content.handle) rl_destroy(app->content.handle);
    app->content = image;
    app->capacity_width = cw;
    app->capacity_height = ch;
    emuru_window_attach(app->window, image.handle, app->width, app->height);
    return 0;
}

int ui_app_init(ui_app *app, const char *title, uint32_t width, uint32_t height,
                uint32_t min_width, uint32_t min_height, uint32_t flags) {
    memset(app, 0, sizeof(*app));
    if (ui_gfx_init(&app->gfx)) return -1;
    app->window = emuru_window_create(title, width, height, min_width, min_height, flags);
    if (!app->window) return -1;
    emuru_window_info info;
    if (!emuru_window_info_get(app->window, &info)) { width = info.width; height = info.height; }
    app->width = width;
    app->height = height;
    app->running = 1;
    app->dirty = 1;
    app->focused = 1;
    /* Pointer preferences shared with the desktop (Settings > Input). */
    desk_settings prefs;
    desk_settings_load(&prefs, 0);
    app->double_click_us = (uint64_t)prefs.double_click_ms * 1000;
    app->single_click = prefs.tap_to_click;
    return ensure_content(app);
}

void ui_app_redraw(ui_app *app) { app->dirty = 1; }

int ui_inside(const ui_app *app, ui_rect r) {
    return app->mouse_x >= r.x && app->mouse_x < r.x + r.w && app->mouse_y >= r.y && app->mouse_y < r.y + r.h;
}

static void handle(ui_app *app, const emuru_event *e) {
    switch (e->kind) {
    case EMURU_EVENT_MOTION:
        app->mouse_x = e->x; app->mouse_y = e->y;
        app->modifiers = e->modifiers;
        break;
    case EMURU_EVENT_BUTTON:
        app->mouse_x = e->x; app->mouse_y = e->y;
        if (e->code == EMURU_BUTTON_LEFT) {
            if (e->value) {
                uint64_t now = emuru_time_us();
                /* A touchpad tap drifts a few pixels between taps: compare
                 * against the time window and a 6 px slop, not the pixel. */
                int dx = e->x - app->last_click_x, dy = e->y - app->last_click_y;
                app->double_click = now - app->last_click_us < app->double_click_us && dx * dx + dy * dy <= 36;
                app->last_click_us = app->double_click ? 0 : now;
                app->last_click_x = e->x;
                app->last_click_y = e->y;
                app->mouse_down = 1;
                /* Single-click mode: the first tap already acted, so the
                 * second tap of a double tap is not a new click. */
                app->mouse_pressed = !(app->single_click && app->double_click);
            } else {
                app->mouse_down = 0;
                app->mouse_released = 1;
            }
        } else if (e->code == EMURU_BUTTON_RIGHT && e->value) {
            app->right_pressed = 1;
        }
        break;
    case EMURU_EVENT_WHEEL:
        app->wheel += e->value;
        break;
    case EMURU_EVENT_KEY:
        app->modifiers = e->modifiers;
        if (e->value) {
            app->key_pressed = e->code;
            if (e->text && app->typed_count < 32) app->typed[app->typed_count++] = e->text;
        }
        break;
    case EMURU_EVENT_RESIZE:
        if (e->x > 0 && e->y > 0) {
            app->width = (uint32_t)e->x;
            app->height = (uint32_t)e->y;
            ensure_content(app);
        }
        break;
    case EMURU_EVENT_VISIBLE:
        app->hidden = e->value == 0;
        if (!app->hidden) app->dirty = 1;
        break;
    case EMURU_EVENT_FOCUS:
        app->focused = e->value;
        if (!e->value) app->mouse_down = 0;
        break;
    case EMURU_EVENT_CLOSE:
        app->running = 0;
        break;
    }
    if (app->event) app->event(app, e);
    app->dirty = 1;
}

static void frame(ui_app *app) {
    ui_gfx *g = &app->gfx;
    ui_gfx_begin(g, app->content.handle, app->width, app->height, 1, UI_WHITE);
    ui_clip_push(g, 0, 0, (float)app->width, (float)app->height);
    if (app->draw) app->draw(app, g);
    ui_clip_pop(g);
    ui_gfx_end(g);
    emuru_window_present(app->window);
    /* Per-frame input edges are consumed by the frame that saw them. */
    app->mouse_pressed = app->mouse_released = app->right_pressed = 0;
    app->wheel = 0;
    app->typed_count = 0;
    app->key_pressed = 0;
    app->double_click = 0;
    if (!app->mouse_down) app->active = 0;
}

void ui_app_run(ui_app *app) {
    while (app->running) {
        emuru_event e;
        uint64_t now = emuru_time_us();
        uint64_t timeout = app->animating ? 1 : 250000;
        /* Frame pacing: full rate when focused, half when merely visible,
         * a slow heartbeat when hidden. Keeps many open apps responsive. */
        uint64_t gap = app->hidden ? 250000 : (app->focused ? 16666 : 50000);
        if (app->animating && app->last_frame_us) {
            uint64_t next = app->last_frame_us + gap;
            timeout = next > now ? next - now : 0;
        }
        if (!app->animating && app->redraw_interval_us) {
            uint64_t next = app->last_frame_us + app->redraw_interval_us;
            uint64_t wait = next > now ? next - now : 1;
            if (wait < timeout) timeout = wait;
        }
        if (app->poll && app->poll_interval_us) {
            uint64_t next = app->last_poll_us + app->poll_interval_us;
            uint64_t wait = next > now ? next - now : 1;
            if (wait < timeout) timeout = wait;
        }
        if (app->dirty && !app->animating) timeout = 0;
        int got = timeout ? emuru_window_next_event(&e, timeout) : emuru_window_next_event(&e, 0);
        if (!got && timeout) got = emuru_window_next_event(&e, 0); /* woken: re-poll */
        if (got) {
            handle(app, &e);
            /* Drain everything already queued before drawing. */
            int burst = 0;
            while (burst++ < 64 && emuru_window_next_event(&e, 0)) handle(app, &e);
        }
        now = emuru_time_us();
        if (app->poll && now - app->last_poll_us >= app->poll_interval_us) {
            app->last_poll_us = now;
            if (app->poll(app)) app->dirty = 1;
        }
        if (app->animating) {
            if (now - app->last_frame_us >= gap - 700) {
                app->frame_us = app->last_frame_us ? now - app->last_frame_us : 16666;
                app->last_frame_us = now;
                frame(app);
                app->dirty = 0;
            }
        } else {
            if (app->redraw_interval_us && now - app->last_frame_us >= app->redraw_interval_us) app->dirty = 1;
            if (app->dirty) {
                app->dirty = 0;
                app->last_frame_us = now;
                frame(app);
            }
        }
    }
    emuru_window_destroy(app->window);
}
