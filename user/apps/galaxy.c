/* Galaxy — a barred spiral of 80,000 stars, animated entirely on the GPU.
 *
 * Each star is three vertices of a triangle that circumscribes a unit disc;
 * the vertex shader (custom TGSI) places it on its orbit from (radius, start
 * angle, height, angular speed) and the time constant, then rotates and
 * projects it. The fragment shader draws a soft disc, blended additively.
 * The CPU builds the star field once and afterwards sends one vec4 of time
 * and camera per frame: the whole galaxy costs one draw call.
 *
 * Differential rotation (inner stars orbit faster) slowly winds the arms, as
 * in a real disc. Drag to tilt and turn, scroll to zoom, Space pauses,
 * + and - change the speed of time, R resets the view.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include "kit.h"

#include "../ui/desk.h"

static ui_app app;
static desk_galaxy *galaxy;
static char status[200];
static float sim_time, speed = 1.0f, yaw = 0.6f, tilt = 1.05f, zoom = 1.0f;
static int paused, dragging, drag_x, drag_y;
static ui_font *f_title, *f_small;
typedef struct { float x, y, b; } bg_star;
static bg_star background[420];

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind == EMURU_EVENT_BUTTON && e->code == EMURU_BUTTON_LEFT) {
        dragging = e->value; drag_x = e->x; drag_y = e->y;
    } else if (e->kind == EMURU_EVENT_MOTION && dragging) {
        yaw -= (e->x - drag_x) * 0.006f;
        tilt += (e->y - drag_y) * 0.004f;
        if (tilt < 0.0f) tilt = 0.0f;
        if (tilt > 1.55f) tilt = 1.55f;
        drag_x = e->x; drag_y = e->y;
    } else if (e->kind == EMURU_EVENT_WHEEL) {
        zoom *= e->value > 0 ? 1.12f : 1.0f / 1.12f;
        if (zoom < 0.4f) zoom = 0.4f;
        if (zoom > 6.0f) zoom = 6.0f;
    } else if (e->kind == EMURU_EVENT_KEY && e->value == 1) {
        if (e->code == EMURU_KEY_SPACE) paused = !paused;
        if (e->code == 13 /* = */ || e->code == 78 /* KP+ */) speed = fminf(speed * 2.0f, 64.0f);
        if (e->code == 12 /* - */ || e->code == 74 /* KP- */) speed = fmaxf(speed * 0.5f, 0.125f);
        if (e->code == 19 /* R */) { yaw = 0.6f; tilt = 1.05f; zoom = 1.0f; speed = 1.0f; paused = 0; }
    }
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    float dt = a->frame_us ? fminf(a->frame_us / 1e6f, 0.1f) : 1.0f / 60.0f;
    if (!paused) sim_time += dt * speed;
    if (!dragging && !paused) yaw += dt * 0.02f;           /* a slow turn of the camera */
    ui_gradient(g, 0, 0, w, h, 0xff05060c, 0xff020205);
    static int seeded;
    if (!seeded) {
        seeded = 1;
        uint32_t s = 12345;
        for (int i = 0; i < 420; ++i) {
            s = s * 1664525u + 1013904223u; float a1 = (s >> 8) / 16777216.0f;
            s = s * 1664525u + 1013904223u; float a2 = (s >> 8) / 16777216.0f;
            s = s * 1664525u + 1013904223u; float a3 = (s >> 8) / 16777216.0f;
            background[i] = (bg_star){ a1, a2, 0.15f + 0.5f * a3 * a3 };
        }
    }
    for (int i = 0; i < 420; ++i) {
        float tw = 0.6f + 0.4f * sinf(sim_time * 0.8f + i);
        ui_fill(g, background[i].x * w, background[i].y * h, 1.4f, 1.4f, UI_ALPHA(0xcfd8ff, (uint32_t)(255 * background[i].b * tw)));
    }
    static uint64_t window_start;
    static int frames, fps;
    uint64_t now = emuru_time_us();
    if (!window_start) window_start = now;
    frames++;
    if (now - window_start >= 1000000) { fps = frames; frames = 0; window_start = now; }
    if (galaxy) {
        /* The window's image can be larger than the window: the galaxy maps
         * onto the visible area only. */
        desk_galaxy_draw(galaxy, g, 0, 0, w, h, (float)a->capacity_width, (float)a->capacity_height, sim_time, yaw, tilt, zoom);
        snprintf(status, sizeof(status), "%d stars and clouds  \xc2\xb7  one draw call  \xc2\xb7  orbits computed on the GPU  \xc2\xb7  %d fps  \xc2\xb7  time x%g%s",
                 desk_galaxy_points(), fps, speed, paused ? "  \xc2\xb7  paused" : "");
    }
    ui_text(g, f_title, 28, 22, 0xffeef2ff, "Galaxy");
    ui_text(g, f_small, 30, 64, 0x99c8d4ff, status);
    const char *hint = "Drag to turn and tilt  \xc2\xb7  Scroll to zoom  \xc2\xb7  + and - change time  \xc2\xb7  Space pauses  \xc2\xb7  R resets";
    float hw = ui_text_width(f_small, hint);
    if (hw + 40 < w) ui_text(g, f_small, (w - hw) * 0.5f, h - 34, 0x80c8d4ff, hint);
    /* Without the pipeline only the message is left, and it does not move. */
    a->animating = galaxy != NULL;
}

int main(void) {
    if (ui_app_init(&app, "Galaxy", 1280, 800, 480, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    ui_theme_remap(2);
    f_title = ui_font_get("display", 34);
    f_small = ui_font_get("ui", 13);
    galaxy = desk_galaxy_create();
    if (!galaxy) snprintf(status, sizeof(status), "This view needs a GPU that runs custom shaders.");
    emuru_log("galaxy: %s (%d points)", galaxy ? "GPU pipeline ready" : "no GPU", desk_galaxy_points());
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
