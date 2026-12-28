/* Fractal — walk into the Mandelbrot set.
 *
 * Click to fly in on the point under the pointer, right click to back out.
 * Each view is computed coarse first and then sharpened, a slice at a time, so
 * it can be seen arriving and the window never stops answering.
 */
#include <emuru/object.h>
#include <stdlib.h>
#include "kit.h"

#define W 720
#define H 480
#define SLICE_US 30000

static ui_app app;
static rl_image_info image;
static double mid_x = -0.6, mid_y = 0, span = 3.4;      /* view width in the plane */
static int block, row, limit, depth;                    /* block 0: finished */

static uint32_t shade(int n, double mag2) {
    if (n >= limit) return 0xff05060a;
    /* Smooth the bands: the escape count plus how far past the edge it got. */
    float t = (float)n + 1 - log2f(0.5f * log2f((float)mag2));
    float p = 0.18f * sqrtf(t > 0 ? t : 0) * 3.1f;
    int r = (int)(127 + 127 * cosf(6.2831f * (p + 0.00f)));
    int gr = (int)(127 + 127 * cosf(6.2831f * (p + 0.15f)));
    int b = (int)(127 + 127 * cosf(6.2831f * (p + 0.30f)));
    return 0xff000000u | (uint32_t)b << 16 | (uint32_t)gr << 8 | (uint32_t)r;
}

static uint32_t sample(int px, int py) {
    double cr = mid_x + (px - W / 2) * span / W, ci = mid_y + (py - H / 2) * span / W;
    /* The two big bulbs never escape; knowing that saves most of the work. */
    double q = (cr - 0.25) * (cr - 0.25) + ci * ci;
    if (q * (q + cr - 0.25) <= 0.25 * ci * ci || (cr + 1) * (cr + 1) + ci * ci <= 0.0625) return shade(limit, 0);
    double x = 0, y = 0, x2 = 0, y2 = 0;
    int n = 0;
    for (; n < limit && x2 + y2 <= 16; ++n) {
        y = 2 * x * y + ci;
        x = x2 - y2 + cr;
        x2 = x * x;
        y2 = y * y;
    }
    return shade(n, x2 + y2);
}

static void restart(void) {
    block = 8;
    row = 0;
    limit = 120 + depth * 28;
    if (limit > 700) limit = 700;
}

static int poll(ui_app *a) {
    (void)a;
    if (!block) return 0;
    uint64_t until = emuru_time_us() + SLICE_US;
    uint32_t *pixels = image.pixels;
    int from = row;
    for (; row < H && (int64_t)(until - emuru_time_us()) > 0; row += block)
        for (int x = 0; x < W; x += block) {
            /* rl packs pixels blue first. */
            uint32_t c = sample(x + block / 2, row + block / 2);
            c = 0xff000000u | (c & 0x0000ff00u) | (c >> 16 & 0xff) | (c & 0xff) << 16;
            for (int dy = 0; dy < block && row + dy < H; ++dy)
                for (int dx = 0; dx < block && x + dx < W; ++dx) pixels[(row + dy) * W + x + dx] = c;
        }
    rl_upload(image.handle, 0, (uint32_t)from, W, (uint32_t)((row < H ? row : H) - from));
    if (row >= H) { row = 0; block /= 2; }
    app.poll_interval_us = block ? 1000 : 50000;
    return 1;
}

static void visit(double x, double y, double s, int d) {
    mid_x = x; mid_y = y; span = s; depth = d;
    restart();
    app.poll_interval_us = 1000;
}

static void draw(ui_app *a, ui_gfx *g) {
    ui_fill(g, 0, 0, (float)a->width, (float)a->height, K.bg);
    float bx = KIT_PAD;
    if (kit_button(a, g, 1, (ui_rect){ bx, 10, 84, KIT_ROW }, "Reset", KIT_PRIMARY)) visit(-0.6, 0, 3.4, 0);
    if (kit_button(a, g, 2, (ui_rect){ bx + 92, 10, 108, KIT_ROW }, "Seahorses", KIT_BUTTON)) visit(-0.7453, 0.1127, 0.012, 8);
    if (kit_button(a, g, 3, (ui_rect){ bx + 208, 10, 88, KIT_ROW }, "Spiral", KIT_BUTTON)) visit(-0.761574, -0.0847596, 0.004, 9);
    if (kit_button(a, g, 4, (ui_rect){ bx + 304, 10, 92, KIT_ROW }, "Elephants", KIT_BUTTON)) visit(0.2825, 0.0100, 0.03, 7);
    if (kit_button_ex(a, g, 5, (ui_rect){ bx + 404, 10, 88, KIT_ROW }, "Zoom out", 0, KIT_BUTTON, depth > 0, 0))
        visit(mid_x, mid_y, span * 3, depth - 1);

    float scale = kit_minf(((float)a->width - 2 * KIT_PAD) / W, ((float)a->height - 92) / H);
    ui_rect view = { floorf(((float)a->width - W * scale) / 2), 52, floorf(W * scale), floorf(H * scale) };
    if (ui_inside(a, view) && (a->mouse_pressed || a->right_pressed) && depth < 40) {
        double px = (a->mouse_x - view.x) / scale - W / 2, py = (a->mouse_y - view.y) / scale - H / 2;
        double x = mid_x + px * span / W, y = mid_y + py * span / W;
        if (a->right_pressed) { if (depth > 0) visit(mid_x, mid_y, span * 3, depth - 1); }
        else visit(x, y, span / 3, depth + 1);
    }
    ui_image(g, image.handle, W, H, (ui_rect){ 0, 0, W, H }, view, 0xffffffff);
    char s[128];
    snprintf(s, sizeof(s), "zoom %.0fx   %s   click to zoom in, right click to zoom out",
             3.4 / span, block ? "drawing" : "done");
    kit_label(g, K.small, (ui_rect){ view.x, view.y + view.h + 8, view.w, 24 }, 0, K.dim, s);
}

int main(void) {
    if (ui_app_init(&app, "Fractal", 752, 572, 420, 360, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    if (rl_image_create(W, H, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &image)) return 1;
    app.draw = draw;
    app.poll = poll;
    app.poll_interval_us = 1000;
    restart();
    ui_app_run(&app);
    return 0;
}
