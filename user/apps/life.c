/* Life — Conway's Game of Life, coloured by age.
 *
 * Draw with the mouse (the right button erases); space runs or stops, S steps,
 * C clears, R scatters and G drops a glider gun. A cell that dies leaves an
 * ember behind, so the paths of gliders stay readable. Nothing is computed or
 * drawn while it is stopped.
 */
#include <emuru/object.h>
#include <stdlib.h>
#include <string.h>
#include "kit.h"

#define COLS 120
#define ROWS 76
#define CELL 7
#define W (COLS * CELL)
#define H (ROWS * CELL)
#define STEP_US 90000
#define EMBER 12

static ui_app app;
static uint8_t age[ROWS][COLS];     /* 0 dead, else generations lived, capped */
static uint8_t ember[ROWS][COLS];   /* fades after a death */
static rl_image_info image;
static int running = 1, generation, population, last_x = -1, last_y = -1;
static uint64_t next_step_us;

static uint32_t colour_of(int x, int y) {
    static const uint32_t ramp[] = { 0xfffff3b0, 0xffffd166, 0xfff79d52, 0xffef6f5e, 0xffc8508c, 0xff7b5cd6, 0xff4f7fe0 };
    int a = age[y][x];
    if (a) {
        int k = a < 4 ? a - 1 : a < 8 ? 3 : a < 16 ? 4 : a < 40 ? 5 : 6;
        return ramp[k];
    }
    if (ember[y][x]) return kit_mix(0xff11131a, 0xff33406b, (float)ember[y][x] / EMBER);
    return 0xff11131a;
}

static void paint_all(void) {
    uint32_t *pixels = image.pixels;
    population = 0;
    for (int y = 0; y < ROWS; ++y)
        for (int x = 0; x < COLS; ++x) {
            uint32_t c = colour_of(x, y);
            if (age[y][x]) ++population;
            for (int dy = 0; dy < CELL; ++dy)
                for (int dx = 0; dx < CELL; ++dx)
                    pixels[(y * CELL + dy) * W + x * CELL + dx] = dy == CELL - 1 || dx == CELL - 1 ? 0xff11131a : c;
        }
    rl_upload(image.handle, 0, 0, W, H);
}

static void step(void) {
    static uint8_t next[ROWS][COLS];
    for (int y = 0; y < ROWS; ++y)
        for (int x = 0; x < COLS; ++x) {
            int n = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if (dx || dy) n += age[(y + dy + ROWS) % ROWS][(x + dx + COLS) % COLS] != 0;
            int lives = age[y][x] ? n == 2 || n == 3 : n == 3;
            next[y][x] = lives ? (age[y][x] < 200 ? age[y][x] + 1 : 200) : 0;
            if (age[y][x] && !lives) ember[y][x] = EMBER;
            else if (ember[y][x]) --ember[y][x];
        }
    memcpy(age, next, sizeof(age));
    ++generation;
}

static void put(int x, int y, int on) {
    x = (x + COLS) % COLS;
    y = (y + ROWS) % ROWS;
    age[y][x] = on ? 1 : 0;
    ember[y][x] = 0;
}

static void clear(void) {
    memset(age, 0, sizeof(age));
    memset(ember, 0, sizeof(ember));
    generation = 0;
}

static void scatter(void) {
    clear();
    for (int y = 0; y < ROWS; ++y)
        for (int x = 0; x < COLS; ++x)
            if (rand() % 5 == 0) put(x, y, 1);
}

/* Gosper's gun: throws a glider every thirty generations. */
static void gun(int left, int top) {
    static const char *rows[9] = {
        "........................O...........",
        "......................O.O...........",
        "............OO......OO............OO",
        "...........O...O....OO............OO",
        "OO........O.....O...OO..............",
        "OO........O...O.OO....O.O...........",
        "..........O.....O.......O...........",
        "...........O...O....................",
        "............OO......................",
    };
    for (int y = 0; y < 9; ++y)
        for (int x = 0; rows[y][x]; ++x)
            if (rows[y][x] == 'O') put(left + x, top + y, 1);
}

static int poll(ui_app *a) {
    (void)a;
    uint64_t now = emuru_time_us();
    if (!running || now < next_step_us) return 0;
    next_step_us = now + STEP_US;
    step();
    paint_all();
    return 1;
}

static void draw(ui_app *a, ui_gfx *g) {
    ui_fill(g, 0, 0, (float)a->width, (float)a->height, K.bg);
    float bx = KIT_PAD, changed = 0;
    if (kit_button(a, g, 1, (ui_rect){ bx, 10, 84, KIT_ROW }, running ? "Pause" : "Run", KIT_PRIMARY)) running = !running;
    if (kit_button_ex(a, g, 2, (ui_rect){ bx + 92, 10, 72, KIT_ROW }, "Step", 0, KIT_BUTTON, !running, 0)) { step(); changed = 1; }
    if (kit_button(a, g, 3, (ui_rect){ bx + 172, 10, 92, KIT_ROW }, "Scatter", KIT_BUTTON)) { scatter(); changed = 1; }
    if (kit_button(a, g, 4, (ui_rect){ bx + 272, 10, 108, KIT_ROW }, "Glider gun", KIT_BUTTON)) { gun(6, 6); changed = 1; }
    if (kit_button(a, g, 5, (ui_rect){ bx + 388, 10, 72, KIT_ROW }, "Clear", KIT_BUTTON)) { clear(); changed = 1; }

    /* The board keeps its shape and is centred in what is left. */
    float room_w = (float)a->width - 2 * KIT_PAD, room_h = (float)a->height - 52 - 40;
    float scale = kit_minf(room_w / W, room_h / H);
    ui_rect board = { floorf(((float)a->width - W * scale) / 2), 52, floorf(W * scale), floorf(H * scale) };
    int inside = ui_inside(a, board);
    if (inside && (a->mouse_down || a->right_pressed)) {
        int x = (int)((a->mouse_x - board.x) / scale) / CELL, y = (int)((a->mouse_y - board.y) / scale) / CELL;
        int on = !a->right_pressed;
        /* Join the samples, so a fast stroke is a line and not dots. */
        int fx = last_x < 0 ? x : last_x, fy = last_y < 0 ? y : last_y;
        int n = abs(x - fx) > abs(y - fy) ? abs(x - fx) : abs(y - fy);
        for (int i = 0; i <= n; ++i) put(fx + (x - fx) * i / (n ? n : 1), fy + (y - fy) * i / (n ? n : 1), on);
        last_x = x; last_y = y;
        changed = 1;
    } else last_x = last_y = -1;
    if (changed) paint_all();
    ui_image(g, image.handle, W, H, (ui_rect){ 0, 0, W, H }, board, 0xffffffff);
    char s[96];
    snprintf(s, sizeof(s), "generation %d   %d alive   draw on the board; the right button erases", generation, population);
    kit_label(g, K.small, (ui_rect){ board.x, board.y + board.h + 8, board.w, 24 }, 0, K.dim, s);
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    uint32_t letter = emuru_key_text(e->code, 0);
    if (letter == ' ') running = !running;
    else if (letter == 's' && !running) step();
    else if (letter == 'c') clear();
    else if (letter == 'r') scatter();
    else if (letter == 'g') gun(6, 6);
    else return;
    paint_all();
}

int main(void) {
    if (ui_app_init(&app, "Life", 872, 632, 500, 400, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    if (rl_image_create(W, H, RL_FORMAT_BGRA8, RL_USAGE_SAMPLED | RL_USAGE_CPU, &image)) return 1;
    srand((unsigned)emuru_time_us());
    /* Open on something already moving. */
    gun(6, 6);
    gun(70, 40);
    paint_all();
    app.draw = draw;
    app.event = event;
    app.poll = poll;
    app.poll_interval_us = STEP_US / 2;
    ui_app_run(&app);
    return 0;
}
