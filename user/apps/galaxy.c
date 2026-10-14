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

#define STARS 72000
#define NEBULAE 2600
#define GLOWS 260
#define POINTS (STARS + NEBULAE + GLOWS)

typedef struct {
    float r, theta, y, omega;        /* orbit */
    float cx, cy, size, bright;      /* triangle corner, sprite size, brightness */
    uint32_t color;                  /* RGBA8 unorm */
} star_vertex;

/* vertex: orbit -> rotate (yaw, tilt) -> perspective -> sprite corner. */
static const char *VS =
    "VERT\n"
    "DCL IN[0]\nDCL IN[1]\nDCL IN[2]\n"
    "DCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\nDCL OUT[2], GENERIC[1]\n"
    "DCL CONST[0..2]\nDCL TEMP[0..4]\n"
    "IMM[0] FLT32 {    0.0000,     1.0000,     0.5000,     0.0000}\n"
    "  0: MAD TEMP[0].x, IN[0].wwww, CONST[0].xxxx, IN[0].yyyy\n"
    "  1: COS TEMP[0].y, TEMP[0].xxxx\n"
    "  2: SIN TEMP[0].z, TEMP[0].xxxx\n"
    "  3: MUL TEMP[1].x, IN[0].xxxx, TEMP[0].yyyy\n"
    "  4: MUL TEMP[1].z, IN[0].xxxx, TEMP[0].zzzz\n"
    "  5: MOV TEMP[1].y, IN[0].zzzz\n"
    "  6: MUL TEMP[2].x, TEMP[1].xxxx, CONST[1].zzzz\n"
    "  7: MAD TEMP[2].x, -TEMP[1].zzzz, CONST[1].wwww, TEMP[2].xxxx\n"
    "  8: MUL TEMP[2].z, TEMP[1].xxxx, CONST[1].wwww\n"
    "  9: MAD TEMP[2].z, TEMP[1].zzzz, CONST[1].zzzz, TEMP[2].zzzz\n"
    " 10: MUL TEMP[3].y, TEMP[1].yyyy, CONST[1].xxxx\n"
    " 11: MAD TEMP[3].y, -TEMP[2].zzzz, CONST[1].yyyy, TEMP[3].yyyy\n"
    " 12: MUL TEMP[3].z, TEMP[1].yyyy, CONST[1].yyyy\n"
    " 13: MAD TEMP[3].z, TEMP[2].zzzz, CONST[1].xxxx, TEMP[3].zzzz\n"
    " 14: ADD TEMP[3].z, TEMP[3].zzzz, CONST[0].wwww\n"
    " 15: RCP TEMP[3].w, TEMP[3].zzzz\n"
    " 16: MUL TEMP[3].w, TEMP[3].wwww, CONST[0].zzzz\n"
    " 17: MUL TEMP[4].x, IN[1].zzzz, CONST[2].xxxx\n"
    " 18: MUL TEMP[4].x, TEMP[4].xxxx, TEMP[3].wwww\n"
    " 19: MAX TEMP[4].x, TEMP[4].xxxx, CONST[2].yyyy\n"
    " 20: MUL TEMP[4].y, TEMP[2].xxxx, TEMP[3].wwww\n"
    " 21: MUL TEMP[4].z, TEMP[3].yyyy, TEMP[3].wwww\n"
    " 22: MAD TEMP[4].y, IN[1].xxxx, TEMP[4].xxxx, TEMP[4].yyyy\n"
    " 23: MAD TEMP[4].z, IN[1].yyyy, TEMP[4].xxxx, TEMP[4].zzzz\n"
    " 24: MUL OUT[0].x, TEMP[4].yyyy, CONST[0].yyyy\n"
    " 25: MOV OUT[0].y, TEMP[4].zzzz\n"
    " 26: MOV OUT[0].z, IMM[0].xxxx\n"
    " 27: MOV OUT[0].w, IMM[0].yyyy\n"
    " 28: MOV OUT[1], IN[1]\n"
    " 29: MUL OUT[2], IN[2], IN[1].wwww\n"
    " 30: END\n";

/* fragment: soft disc, (1 - d^2)^2, scaled by colour * brightness. */
static const char *FS =
    "FRAG\n"
    "DCL IN[0], GENERIC[0], PERSPECTIVE\nDCL IN[1], GENERIC[1], PERSPECTIVE\n"
    "DCL OUT[0], COLOR\nDCL TEMP[0]\n"
    "IMM[0] FLT32 {    1.0000,     0.0000,     0.0000,     0.0000}\n"
    "  0: DP2 TEMP[0].x, IN[0].xyyy, IN[0].xyyy\n"
    "  1: ADD TEMP[0].x, IMM[0].xxxx, -TEMP[0].xxxx\n"
    "  2: MAX TEMP[0].x, TEMP[0].xxxx, IMM[0].yyyy\n"
    "  3: MUL TEMP[0].x, TEMP[0].xxxx, TEMP[0].xxxx\n"
    "  4: MUL OUT[0], IN[1], TEMP[0].xxxx\n"
    "  5: END\n";

static ui_app app;
static rl_buffer stars;
static rl_pipeline pipeline;
static int gpu_ok;
static char status[160];
static float sim_time, speed = 1.0f, yaw = 0.6f, tilt = 1.05f, zoom = 1.0f;
static int paused, dragging, drag_x, drag_y;
static ui_font *f_title, *f_small;
typedef struct { float x, y, b; } bg_star;
static bg_star background[420];

/* xorshift64* and a Box-Muller gaussian: deterministic galaxy every run. */
static uint64_t seed = 0x9e3779b97f4a7c15ull;
static float rnd(void) {
    seed ^= seed >> 12; seed ^= seed << 25; seed ^= seed >> 27;
    return (float)((seed * 0x2545f4914f6cdd1dull) >> 40) / 16777216.0f;
}
static float gauss(void) {
    float u = rnd() + 1e-7f, v = rnd();
    return sqrtf(-2.0f * logf(u)) * cosf(6.2831853f * v);
}

static uint32_t rgba(float r, float g, float b, float a) {
    #define C(v) ((uint32_t)(fminf(fmaxf(v, 0.0f), 1.0f) * 255.0f + 0.5f))
    return C(r) | C(g) << 8 | C(b) << 16 | C(a) << 24;
    #undef C
}

static void emit(star_vertex *v, float r, float theta, float y, float omega, float size, float bright, uint32_t color) {
    static const float corner[3][2] = { { 0.0f, 2.0f }, { -1.7320508f, -1.0f }, { 1.7320508f, -1.0f } };
    for (int k = 0; k < 3; ++k)
        v[k] = (star_vertex){ r, theta, y, omega, corner[k][0], corner[k][1], size, bright, color };
}

/* Angular speed for a flat-ish rotation curve with a solid-body core. */
static float omega_at(float r) { return 0.11f + 0.06f / (r + 0.25f); }

static int build_galaxy(void) {
    size_t bytes = (size_t)POINTS * 3 * sizeof(star_vertex);
    void *map;
    if (rl_buffer_create((uint32_t)bytes, RL_BUFFER_VERTEX, &stars, &map)) return -1;
    star_vertex *v = map;
    const float arm_wind = 3.6f;   /* logarithmic spiral: theta = ln(r) * wind */
    for (int i = 0; i < STARS; ++i, v += 3) {
        float u = rnd();
        float r = -logf(1.0f - u * 0.985f) * 0.30f;
        if (r > 1.7f) r = 1.7f * rnd();
        float theta, y;
        int in_arm = rnd() < 0.62f && r > 0.12f;
        if (in_arm) {
            int arm = (int)(rnd() * 2.0f);
            theta = arm * 3.14159265f + logf(r / 0.12f + 1.0f) * arm_wind + gauss() * (0.18f + 0.10f * r);
        } else {
            theta = rnd() * 6.2831853f;
        }
        /* A short bar: inner stars stretch along one axis. */
        float bulge = expf(-r * 7.0f);
        y = gauss() * (0.018f + 0.10f * bulge);
        float size = 0.0034f + 0.0046f * rnd() * rnd();
        float bright;
        uint32_t color;
        float t = rnd();
        if (r < 0.22f) {            /* old, warm core */
            bright = 0.22f + 0.30f * rnd();         /* dense: keep each star dim */
            color = rgba(1.0f, 0.82f - 0.1f * t, 0.58f - 0.12f * t, 1.0f);
        } else if (in_arm) {        /* young, hot arm stars */
            bright = 0.45f + 0.55f * rnd();
            color = t < 0.75f ? rgba(0.70f, 0.80f, 1.0f, 1.0f) : rgba(1.0f, 0.95f, 0.88f, 1.0f);
        } else {
            bright = 0.25f + 0.35f * rnd();
            color = rgba(1.0f, 0.90f, 0.78f, 1.0f);
        }
        emit(v, r, theta, y, omega_at(r), size, bright * 0.85f, color);
    }
    for (int i = 0; i < NEBULAE; ++i, v += 3) {
        /* Star-forming clouds and dust glow along the arms. */
        float r = 0.2f + powf(rnd(), 0.9f) * 1.2f;
        int arm = (int)(rnd() * 2.0f);
        float theta = arm * 3.14159265f + logf(r / 0.12f + 1.0f) * arm_wind + gauss() * 0.12f;
        int pink = rnd() < 0.35f;
        uint32_t color = pink ? rgba(1.0f, 0.36f, 0.58f, 1.0f) : rgba(0.38f, 0.52f, 1.0f, 1.0f);
        emit(v, r, theta, gauss() * 0.012f, omega_at(r), 0.022f + 0.04f * rnd(), pink ? 0.16f : 0.10f, color);
    }
    for (int i = 0; i < GLOWS; ++i, v += 3) {
        float r = fabsf(gauss()) * 0.10f;
        emit(v, r, rnd() * 6.2831853f, gauss() * 0.03f, omega_at(r), 0.06f + 0.10f * rnd(), 0.022f,
             rgba(1.0f, 0.80f, 0.55f, 1.0f));
    }
    for (uint32_t o = 0; o < bytes; o += 32768) rl_upload(stars, o, 0, (uint32_t)(bytes - o > 32768 ? 32768 : bytes - o), 0);
    for (int i = 0; i < 420; ++i) background[i] = (bg_star){ rnd(), rnd(), 0.15f + 0.5f * rnd() * rnd() };
    return 0;
}

static int create_pipeline(void) {
    rl_shader vs, fs;
    if (rl_shader_create(RL_STAGE_VERTEX, VS, &vs) || rl_shader_create(RL_STAGE_FRAGMENT, FS, &fs)) return -1;
    rl_pipeline_desc d;
    memset(&d, 0, sizeof(d));
    d.vertex_shader = vs;
    d.fragment_shader = fs;
    d.stride = sizeof(star_vertex);
    d.attribute_count = 3;
    d.attributes[0] = (rl_vertex_attribute){ RL_FLOAT4, 0 };
    d.attributes[1] = (rl_vertex_attribute){ RL_FLOAT4, 16 };
    d.attributes[2] = (rl_vertex_attribute){ RL_UNORM8X4, 32 };
    d.topology = RL_TRIANGLES;
    d.blend = RL_BLEND_ADDITIVE;
    d.depth = RL_DEPTH_NONE;
    d.cull = RL_CULL_NONE;
    return rl_pipeline_create(&d, &pipeline);
}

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
    if (gpu_ok) {
        ui_gfx_flush(g);
        g->batch_kind = 0;
        float aspect = w / (h > 0 ? h : 1);
        float consts[12] = {
            sim_time, 1.0f / aspect, 1.65f * zoom, 2.6f,
            cosf(tilt), sinf(tilt), cosf(yaw), sinf(yaw),
            1.0f, 2.2f / h, 0, 0,
        };
        /* The window's image can be larger than the window: map clip space
         * onto the visible area, then restore the full-image viewport. */
        rl_cmd_viewport(&g->commands, 0, 0, w, h, 0, 1);
        rl_cmd_pipeline(&g->commands, pipeline);
        rl_cmd_vertex_buffer(&g->commands, stars, 0);
        rl_cmd_constants(&g->commands, RL_STAGE_VERTEX, consts, 3);
        rl_cmd_draw(&g->commands, 0, POINTS * 3);
        rl_cmd_viewport(&g->commands, 0, 0, (float)a->capacity_width, (float)a->capacity_height, 0, 1);
        snprintf(status, sizeof(status), "%d stars and clouds  \xc2\xb7  one draw call  \xc2\xb7  orbits computed on the GPU  \xc2\xb7  %d fps  \xc2\xb7  time x%g%s",
                 POINTS, fps, speed, paused ? "  \xc2\xb7  paused" : "");
    }
    ui_text(g, f_title, 28, 22, 0xffeef2ff, "Galaxy");
    ui_text(g, f_small, 30, 64, 0x99c8d4ff, status);
    const char *hint = "Drag to turn and tilt  \xc2\xb7  Scroll to zoom  \xc2\xb7  + and - change time  \xc2\xb7  Space pauses  \xc2\xb7  R resets";
    float hw = ui_text_width(f_small, hint);
    if (hw + 40 < w) ui_text(g, f_small, (w - hw) * 0.5f, h - 34, 0x80c8d4ff, hint);
    a->animating = 1;
}

int main(void) {
    if (ui_app_init(&app, "Galaxy", 1280, 800, 480, 320, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    ui_theme_remap(2);
    f_title = ui_font_get("display", 34);
    f_small = ui_font_get("ui", 13);
    gpu_ok = build_galaxy() == 0 && create_pipeline() == 0;
    if (!gpu_ok) snprintf(status, sizeof(status), "Galaxy needs the host GPU (VirGL): custom shaders are not available in software");
    emuru_log("galaxy: %s (%d points)", gpu_ok ? "GPU pipeline ready" : "no GPU", POINTS);
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
