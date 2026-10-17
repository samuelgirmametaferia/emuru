/* Tiles — slide numbered tiles on a 4x4 board; equal tiles merge.
 *
 * Arrow keys, WASD or a drag/swipe move every tile as far as it goes; two
 * equal tiles that meet become one with their sum, once per move. Each move
 * adds a 2 (or, rarely, a 4). Reach 2048 to win, then keep going if you like.
 * U / Ctrl+Z undoes one move, N starts again. The best score is kept in
 * ~/.config/tiles.best.
 *
 * Tiles are objects with a previous and a current cell, so a move animates:
 * slides ease over 110 ms, then merged tiles pop and new tiles grow in.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include "kit.h"

#define N 4
#define MAX_TILES 32
#define SLIDE_US 110000
#define POP_US 140000
static const char *best_path(void) {
    static char path[200];
    if (!path[0]) ui_home_path(path, sizeof(path), ".config/tiles.best");
    return path;
}
#define BEST_PATH best_path()

typedef struct {
    int value;              /* 0 = slot unused */
    int r, c;               /* current cell */
    int pr, pc;             /* cell at the start of the last move */
    int merged;             /* became this value in the last move: pops */
    int fresh;              /* appeared after the last move: grows in */
    int dying;              /* absorbed this move: drawn sliding, then gone */
} tile;

typedef struct {
    tile tiles[MAX_TILES];
    int score;
    int won, kept_going;
} state;

static ui_app app;
static state game, undo_state;
static int can_undo, best;
static uint64_t move_at;
static uint32_t rng;
static ui_font *f_num[5], *f_score, *f_head;
static int drag_active, drag_x, drag_y;

static uint32_t next_random(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static tile *at(state *s, int r, int c) {
    for (int i = 0; i < MAX_TILES; ++i)
        if (s->tiles[i].value && !s->tiles[i].dying && s->tiles[i].r == r && s->tiles[i].c == c) return &s->tiles[i];
    return 0;
}

static void spawn(state *s) {
    int empty[N * N], count = 0;
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c)
            if (!at(s, r, c)) empty[count++] = r * N + c;
    if (!count) return;
    int cell = empty[next_random() % (uint32_t)count];
    for (int i = 0; i < MAX_TILES; ++i)
        if (!s->tiles[i].value) {
            tile *t = &s->tiles[i];
            memset(t, 0, sizeof(*t));
            t->value = next_random() % 10 ? 2 : 4;
            t->r = t->pr = cell / N;
            t->c = t->pc = cell % N;
            t->fresh = 1;
            return;
        }
}

static void load_best(void) {
    emuru_file f;
    char buf[24] = "";
    if (emuru_namespace_open(emuru_root_namespace(), BEST_PATH, EMURU_OPEN_READ, &f) < 0) return;
    long n = emuru_file_read(f, 0, buf, sizeof(buf) - 1);
    emuru_object_close(f.token);
    if (n > 0) { buf[n] = 0; best = atoi(buf); }
}

static void save_best(void) {
    emuru_file f;
    char buf[24];
    int n = snprintf(buf, sizeof(buf), "%d\n", best);
    char config[200];
    ui_home_path(config, sizeof(config), ".config");
    emuru_namespace_create_directory(emuru_root_namespace(), config);
    if (emuru_namespace_open(emuru_root_namespace(), BEST_PATH,
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) return;
    emuru_file_write(f, 0, buf, (size_t)n);
    emuru_object_close(f.token);
}

static void new_game(void) {
    memset(&game, 0, sizeof(game));
    spawn(&game);
    spawn(&game);
    can_undo = 0;
    move_at = emuru_time_us();
}

/* Drops tiles absorbed by the previous move and clears its animation marks. */
static void settle(state *s) {
    for (int i = 0; i < MAX_TILES; ++i) {
        tile *t = &s->tiles[i];
        if (t->dying) t->value = 0;
        t->pr = t->r;
        t->pc = t->c;
        t->merged = t->fresh = 0;
    }
}

/* dr, dc: direction of travel. Returns 1 if anything moved. */
static int slide(int dr, int dc) {
    state before = game;
    settle(&game);
    int moved = 0;
    /* Walk cells starting from the edge the tiles travel towards. */
    for (int line = 0; line < N; ++line) {
        int merged_into[N] = { 0 };
        for (int step = 0; step < N; ++step) {
            int r = dr ? (dr > 0 ? N - 1 - step : step) : line;
            int c = dc ? (dc > 0 ? N - 1 - step : step) : line;
            tile *t = at(&game, r, c);
            if (!t) continue;
            int nr = r, nc = c;
            for (;;) {
                int tr = nr + dr, tc = nc + dc;
                if (tr < 0 || tr >= N || tc < 0 || tc >= N) break;
                tile *other = at(&game, tr, tc);
                if (!other) { nr = tr; nc = tc; continue; }
                int index = dr ? tr : tc;
                if (other->value == t->value && !merged_into[index] && !other->merged) {
                    /* Merge: this tile slides onto the other and is absorbed. */
                    other->value *= 2;
                    other->merged = 1;
                    merged_into[index] = 1;
                    game.score += other->value;
                    if (other->value == 2048 && !game.won) game.won = 1;
                    t->dying = 1;
                    nr = tr;
                    nc = tc;
                }
                break;
            }
            if (nr != r || nc != c) moved = 1;
            t->r = nr;
            t->c = nc;
        }
    }
    if (!moved) {
        game = before;
        return 0;
    }
    undo_state = before;
    settle(&undo_state);
    can_undo = 1;
    spawn(&game);
    if (game.score > best) { best = game.score; save_best(); }
    move_at = emuru_time_us();
    return 1;
}

static int game_over(void) {
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c) {
            tile *t = at(&game, r, c);
            if (!t) return 0;
            tile *right = c + 1 < N ? at(&game, r, c + 1) : 0;
            tile *down = r + 1 < N ? at(&game, r + 1, c) : 0;
            if ((right && right->value == t->value) || (down && down->value == t->value)) return 0;
        }
    return 1;
}

/* Warm-to-cool ramp by doubling: 2 is pale sand, 2048 deep violet. */
static uint32_t tile_color(int value, uint32_t *text) {
    static const uint32_t ramp[] = {
        0xffeee4d6, 0xffeedcc0, 0xfff2b179, 0xfff59563, 0xfff67c5f, 0xffe8595a,
        0xffd94f86, 0xffb94fb0, 0xff8f57c9, 0xff6a5fd6, 0xff4b5fd1, 0xff2f8fb8,
    };
    int level = 0;
    for (int v = value; v > 2; v >>= 1) level++;
    if (level >= (int)(sizeof(ramp) / sizeof(ramp[0]))) level = (int)(sizeof(ramp) / sizeof(ramp[0])) - 1;
    *text = level < 2 ? 0xff5b5148 : 0xfffdfaf6;
    return ramp[level];
}

static float ease_out(float t) { return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t); }

static void do_undo(void) {
    if (!can_undo) return;
    game = undo_state;
    can_undo = 0;
    move_at = emuru_time_us() - SLIDE_US - POP_US;
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    ui_fill(g, 0, 0, w, h, K.bg);
    uint64_t now = emuru_time_us();
    float since = (float)(now - move_at);
    float slide_t = kit_clampf(since / SLIDE_US, 0, 1);
    float pop_t = kit_clampf((since - SLIDE_US) / POP_US, 0, 1);
    a->animating = since < SLIDE_US + POP_US;

    /* Header: title, score, best, buttons. */
    float head = 96, side = kit_minf(w - 2 * KIT_PAD, h - head - 64);
    if (side < 200) side = 200;
    float bx = (w - side) * 0.5f, by = head + 8;
    ui_text_box(g, f_head, (ui_rect){ bx, 12, side * 0.4f, 48 }, 0, K.text, "Tiles");
    char line[48];
    float cw = 92;
    for (int k = 0; k < 2; ++k) {
        ui_rect box = { bx + side - (2 - k) * (cw + 8) + 8, 14, cw, 48 };
        ui_round(g, box.x, box.y, box.w, box.h, 8, K.panel);
        ui_text_box(g, K.small, (ui_rect){ box.x, box.y + 4, box.w, 16 }, 1, K.dim, k ? "BEST" : "SCORE");
        snprintf(line, sizeof(line), "%d", k ? best : game.score);
        ui_text_box(g, f_score, (ui_rect){ box.x, box.y + 18, box.w, 28 }, 1, K.text, line);
    }
    if (kit_button(a, g, 1, (ui_rect){ bx, 66, 96, 28 }, "New game", KIT_PRIMARY)) new_game();
    if (kit_button_ex(a, g, 2, (ui_rect){ bx + 104, 66, 72, 28 }, "Undo", 0, KIT_BUTTON, can_undo, 0)) do_undo();
    ui_text_box(g, K.small, (ui_rect){ bx + 184, 66, side - 184, 28 }, 2, K.faint, "arrows, WASD or swipe");

    /* Board */
    float gap = side * 0.03f, cell = (side - gap * (N + 1)) / N, radius = cell * 0.08f;
    ui_shadow(g, bx, by + 6, side, side, 14, 24, 0x33000000);
    ui_round(g, bx, by, side, side, 14, K.dark ? 0xff3a352f : 0xffbbada0);
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c)
            ui_round(g, bx + gap + c * (cell + gap), by + gap + r * (cell + gap), cell, cell, radius,
                     K.dark ? 0xff4a443d : 0xffcdc1b4);
    /* Dying tiles first, so the surviving merged tile is drawn above them. */
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < MAX_TILES; ++i) {
            tile *t = &game.tiles[i];
            if (!t->value || (pass == 0) != (t->dying != 0)) continue;
            if (t->dying && slide_t >= 1) continue;
            float e = ease_out(slide_t);
            float fr = t->pr + (t->r - t->pr) * e, fc = t->pc + (t->c - t->pc) * e;
            float scale = 1;
            if (t->fresh) scale = slide_t < 1 ? 0 : 0.3f + 0.7f * ease_out(pop_t);
            if (t->merged && slide_t >= 1) scale = 1 + 0.14f * sinf(pop_t * 3.14159f);
            if (scale <= 0) continue;
            int shown = t->merged && slide_t < 1 ? t->value / 2 : t->value;
            float size = cell * scale;
            float x = bx + gap + fc * (cell + gap) + (cell - size) * 0.5f;
            float y = by + gap + fr * (cell + gap) + (cell - size) * 0.5f;
            uint32_t text;
            uint32_t color = tile_color(shown, &text);
            ui_round(g, x, y, size, size, radius * scale, color);
            snprintf(line, sizeof(line), "%d", shown);
            int digits = (int)strlen(line);
            ui_font *font = f_num[digits > 4 ? 4 : digits - 1];
            if (scale > 0.6f) ui_text_box(g, font, (ui_rect){ x, y, size, size }, 1, text, line);
        }

    /* Win / game-over veil */
    const char *title = 0, *sub = 0;
    if (game.won && !game.kept_going) { title = "You made 2048"; sub = "Keep going, or start a new game"; }
    else if (!a->animating && game_over()) { title = "No moves left"; sub = can_undo ? "Undo, or start a new game" : "Start a new game"; }
    if (title) {
        ui_round(g, bx, by, side, side, 14, K.dark ? 0xc0201c18 : 0xc0f5efe6);
        ui_text_box(g, f_head, (ui_rect){ bx, by + side * 0.34f, side, 48 }, 1, K.text, title);
        ui_text_box(g, K.body, (ui_rect){ bx, by + side * 0.34f + 50, side, 24 }, 1, K.dim, sub);
        if (game.won && !game.kept_going &&
            kit_button(a, g, 3, (ui_rect){ bx + side * 0.5f - 70, by + side * 0.34f + 88, 140, 36 }, "Keep going", KIT_PRIMARY))
            game.kept_going = 1;
    }

    /* Swipe: a drag of 30 px or more on the board is a move. */
    ui_rect board = { bx, by, side, side };
    if (a->mouse_pressed && ui_inside(a, board) && !title) { drag_active = 1; drag_x = a->mouse_x; drag_y = a->mouse_y; }
    if (drag_active && a->mouse_released) {
        int dx = a->mouse_x - drag_x, dy = a->mouse_y - drag_y;
        drag_active = 0;
        if (abs(dx) >= 30 || abs(dy) >= 30) {
            if (abs(dx) > abs(dy)) slide(0, dx > 0 ? 1 : -1);
            else slide(dy > 0 ? 1 : -1, 0);
        }
    }
}

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    if (game.won && !game.kept_going && e->code != EMURU_KEY_ENTER) {
        uint32_t letter = emuru_key_text(e->code, 0);
        if (letter != 'n' && letter != 'u' && letter != 'z') return;
    }
    if (game.won && !game.kept_going && e->code == EMURU_KEY_ENTER) { game.kept_going = 1; return; }
    uint32_t letter = emuru_key_text(e->code, 0);
    if ((e->modifiers & EMURU_MOD_CTRL) && letter == 'z') { do_undo(); return; }
    switch (e->code) {
    case EMURU_KEY_UP: slide(-1, 0); return;
    case EMURU_KEY_DOWN: slide(1, 0); return;
    case EMURU_KEY_LEFT: slide(0, -1); return;
    case EMURU_KEY_RIGHT: slide(0, 1); return;
    default: break;
    }
    if (letter == 'w') slide(-1, 0);
    else if (letter == 's') slide(1, 0);
    else if (letter == 'a') slide(0, -1);
    else if (letter == 'd') slide(0, 1);
    else if (letter == 'u') do_undo();
    else if (letter == 'n') new_game();
}

int main(void) {
    if (ui_app_init(&app, "Tiles", 560, 700, 360, 480, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    static const int sizes[5] = { 44, 40, 34, 28, 22 };
    for (int i = 0; i < 5; ++i) f_num[i] = ui_font_get("display", sizes[i]);
    f_score = ui_font_get("ui-bold", 20);
    f_head = ui_font_get("display", 36);
    rng = (uint32_t)emuru_time_us() | 1;
    load_best();
    new_game();
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
