/* Orbit — throw planets round a star.
 *
 * Press where a planet should start, drag the way it should go and let go: the
 * line shows where it will fly before you do. Planets pull only towards the
 * star, fall in if they touch it, and draw their own paths, which fade.
 */
#include <emuru/object.h>
#include <stdlib.h>
#include "kit.h"

#define W 840
#define H 560
#define BODIES 48
#define STEP_US 33000
#define SKY 0xff0b0d14
#define GM 900000.0f
#define SUN 16.0f

typedef struct { float x, y, vx, vy; uint32_t colour; int alive; } body;

static ui_app app;
static body planet[BODIES];
static rl_image_info sky;
static int aiming, next_slot, paused, ticks;
static float aim_x, aim_y;
static uint64_t next_step_us;

static const uint32_t palette[] = { 0xff6ec6ff, 0xffffb86b, 0xff9be37a, 0xfff78fd0, 0xffc7a6ff, 0xffffe27a, 0xff6fe3d0 };

static void spot(float x, float y, uint32_t c) {
    uint32_t *p = sky.pixels;
    int ix = (int)x, iy = (int)y;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx)
            if (ix + dx >= 0 && ix + dx < W && iy + dy >= 0 && iy + dy < H) p[(iy + dy) * W + ix + dx] = c;
}

/* One small step of gravity; returns 0 once the star has it. */
static int fall(body *b, float dt) {
    float dx = W / 2.0f - b->x, dy = H / 2.0f - b->y, r2 = dx * dx + dy * dy, r = sqrtf(r2);
    if (r < SUN) return 0;
    float a = GM / r2 / r;
    b->vx += dx * a * dt;
    b->vy += dy * a * dt;
    b->x += b->vx * dt;
    b->y += b->vy * dt;
    return 1;
}

static void throw_planet(float x, float y, float vx, float vy) {
    planet[next_slot] = (body){ x, y, vx, vy, palette[next_slot % 7], 1 };
    next_slot = (next_slot + 1) % BODIES;
}

/* A planet on a circle, a little off so the paths cross. */
static void ringed(float radius, float angle, float stretch) {
    float v = sqrtf(GM / radius) * stretch;
    throw_planet(W / 2.0f + radius * cosf(angle), H / 2.0f + radius * sinf(angle), -v * sinf(angle), v * cosf(angle));
}

static void system_of_five(void) {
    for (int i = 0; i < 5; ++i) ringed(60.0f + 45.0f * i, 1.3f * i, i % 2 ? 1.08f : 0.95f);
}

static void clear(void) {
    memset(planet, 0, sizeof(planet));
    for (int i = 0; i < W * H; ++i) ((uint32_t *)sky.pixels)[i] = SKY;
    rl_upload(sky.handle, 0, 0, W, H);
}

static void tick(void) {
    uint32_t *p = sky.pixels;
    if (++ticks % 3 == 0)       /* old path fades towards the sky */
        for (int i = 0; i < W * H; ++i)
            if (p[i] != SKY) {
                uint32_t c = p[i], out = 0xff000000u;
                for (int s = 0; s <= 16; s += 8) {
                    int v = (int)((c >> s) & 0xff), to = (int)((SKY >> s) & 0xff);
                    v += (to - v) / 10 + (v > to ? -1 : v < to ? 1 : 0);
                    out |= (uint32_t)v << s;
                }
                p[i] = out;
            }
    for (int i = 0; i < BODIES; ++i) {
        body *b = &planet[i];
        for (int k = 0; b->alive && k < 8; ++k) {
            b->alive = fall(b, STEP_US / 8e6f);
            if (b->x < -W || b->x > 2 * W || b->y < -H || b->y > 2 * H) b->alive = 0;
            if (b->alive) spot(b->x - 1, b->y - 1, b->colour);
        }
    }
    rl_upload(sky.handle, 0, 0, W, H);
}

static int poll(ui_app *a) {
    (void)a;
    uint64_t now = emuru_time_us();
    if (paused || now < next_step_us) return 0;
    next_step_us = now + STEP_US;
    tick();
    return 1;
}

static void draw(ui_app *a, ui_gfx *g) {
    ui_fill(g, 0, 0, (float)a->width, (float)a->height, K.bg);
    float bx = KIT_PAD;
    if (kit_button(a, g, 1, (ui_rect){ bx, 10, 84, KIT_ROW }, paused ? "Run" : "Pause", KIT_PRIMARY)) paused = !paused;
    if (kit_button(a, g, 2, (ui_rect){ bx + 92, 10, 124, KIT_ROW }, "Five planets", KIT_BUTTON)) system_of_five();
    if (kit_button(a, g, 3, (ui_rect){ bx + 224, 10, 72, KIT_ROW }, "Clear", KIT_BUTTON)) clear();

    float scale = kit_minf(((float)a->width - 2 * KIT_PAD) / W, ((float)a->height - 92) / H);
    ui_rect view = { floorf(((float)a->width - W * scale) / 2), 52, floorf(W * scale), floorf(H * scale) };
    float mx = (a->mouse_x - view.x) / scale, my = (a->mouse_y - view.y) / scale;
    if (a->mouse_pressed && ui_inside(a, view)) { aiming = 1; aim_x = mx; aim_y = my; }
    ui_image(g, sky.handle, W, H, (ui_rect){ 0, 0, W, H }, view, 0xffffffff);
    ui_clip_push(g, view.x, view.y, view.w, view.h);
    float cx = view.x + view.w / 2, cy = view.y + view.h / 2;
    ui_circle(g, cx, cy, (SUN + 6) * scale, 0x40ffcf5c);
    ui_circle(g, cx, cy, SUN * scale, 0xffffcf5c);
    for (int i = 0; i < BODIES; ++i)
        if (planet[i].alive) ui_circle(g, view.x + planet[i].x * scale, view.y + planet[i].y * scale, 6 * scale, planet[i].colour);
    if (aiming) {
        body ghost = { aim_x, aim_y, (mx - aim_x) * 1.6f, (my - aim_y) * 1.6f, 0, 1 };
        for (int i = 0; i < 360 && fall(&ghost, 1.0f / 120); ++i)
            if (i % 6 == 0) ui_circle(g, view.x + ghost.x * scale, view.y + ghost.y * scale, 1.6f, 0xc0ffffff);
        ui_circle(g, view.x + aim_x * scale, view.y + aim_y * scale, 6 * scale, palette[next_slot % 7]);
        if (a->mouse_released) {
            throw_planet(aim_x, aim_y, (mx - aim_x) * 1.6f, (my - aim_y) * 1.6f);
            aiming = 0;
        } else if (!a->mouse_down) aiming = 0;
    }
    ui_clip_pop(g);
    kit_label(g, K.small, (ui_rect){ view.x, view.y + view.h + 8, view.w, 24 }, 0, K.dim,
              "Press where a planet starts, drag the way it should go, and let go.");
}

int main(void) {
    if (ui_app_init(&app, "Orbit", 872, 652, 500, 420, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    if (rl_image_create(W, H, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &sky)) return 1;
    clear();
    system_of_five();
    app.draw = draw;
    app.poll = poll;
    app.poll_interval_us = STEP_US / 2;
    ui_app_run(&app);
    return 0;
}
