/* libui — Emuru's GPU UI toolkit.
 *
 * Everything is drawn by Rayleigh on the GPU: rounded rectangles and soft
 * shadows are signed-distance quads, text is a coverage-mask atlas, images are
 * textured quads. Primitives are batched by (pipeline, texture) and streamed
 * in one command buffer per frame.
 */
#ifndef EMURU_UI_H
#define EMURU_UI_H
#include <stdint.h>
#include <stddef.h>
#include <rayleigh.h>
#include <emuru/window.h>

/* Colours are 0xAARRGGBB. */
#define UI_RGB(r, g, b) (0xff000000u | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define UI_ALPHA(c, a) (((c) & 0x00ffffffu) | ((uint32_t)(a) << 24))

/* Legacy literal palette. Apps may keep using these literals: the active
 * rice's colour map (theme.ini `map.RRGGBB=RRGGBB`) re-colours them at draw
 * time, so one app binary is correct under every rice. New code should prefer
 * the semantic tokens from ui_theme_get(). */
#define UI_ACCENT_LITERAL 0xff0078d7u
#define UI_ACCENT        0xff0078d7u
#define UI_ACCENT_DARK   0xff005a9eu
#define UI_ACCENT_LIGHT  0xff429ce3u
#define UI_WHITE         0xffffffffu
#define UI_BLACK         0xff000000u
#define UI_TEXT          0xff000000u
#define UI_TEXT_DIM      0xff5d5d5du
#define UI_SURFACE       0xfff2f2f2u
#define UI_BORDER        0xffcccccc
#define UI_HOVER         0xffe5f1fbu
#define UI_PRESSED       0xffcce4f7u

/* ---- rices: theme tokens ------------------------------------------------ */
typedef struct ui_theme {
    char name[32];
    int dark;
    uint32_t bg, surface, panel, text, dim, border, accent, accent_text, hover, danger, ok, warn;
    float text_bias;      /* SDF weight tweak: + heavier, - lighter */
    float radius;         /* preferred corner radius */
    char font_ui[40], font_ui_bold[40], font_display[40], font_mono[40], font_mono_bold[40], font_icons[40];
    struct { uint32_t from, to; } map[128];
    int map_count;
} ui_theme;
const ui_theme *ui_theme_get(void);
/* Re-colours an ARGB value through the active rice's map (alpha preserved). */
uint32_t ui_theme_color(uint32_t argb);
/* Colour remap: 0 off, 1 full (default), 2 accents only. Natively dark apps
 * (3D, video, terminal) use 2 so neutrals stay literal but the rice accent
 * still applies. */
void ui_theme_remap(int mode);
/* Rice switching: the user's choice lives in /home/system/.rice. Any app may
 * write a request; /system/init owns the session and replaces the desktop. */
int ui_rice_requested(char *out, size_t size);
int ui_rice_request(const char *name);

typedef struct { float x, y, w, h; } ui_rect;

/* One glyph at a given font size. x,y,w,h address the SDF atlas; left/top/dw/dh
 * and advance are already scaled to the font's pixel size. */
typedef struct {
    uint32_t codepoint;
    uint16_t x, y, w, h;
    float left, top, advance, dw, dh;
} ui_glyph;

struct ui_family;
typedef struct ui_font {
    int size, ascent, descent, line_height;
    float scale;                 /* size / atlas base size */
    float sharpness;             /* SDF edge slope for this size */
    uint32_t atlas_width, atlas_height;
    rl_image atlas;
    struct ui_family *family;
} ui_font;

/* Fonts are resolved through the active rice: "ui", "ui-bold", "display",
 * "mono", "mono-bold", "icons". Legacy names ("ui-regular", "ui-semibold",
 * "ui-light") are accepted. */
ui_font *ui_font_get(const char *name, int size);
const ui_glyph *ui_font_glyph(const ui_font *font, uint32_t codepoint);
float ui_text_width(const ui_font *font, const char *utf8);
float ui_text_width_n(const ui_font *font, const char *utf8, size_t bytes);
float ui_font_kerning(const ui_font *font, uint32_t a, uint32_t b);
uint32_t ui_utf8_next(const char **cursor);

/* Material Symbols icon codepoints. */
enum {
    ICON_FOLDER = 0xe2c7, ICON_FOLDER_OPEN = 0xe2c8, ICON_DOCUMENT = 0xe873, ICON_TERMINAL = 0xeb8e,
    ICON_NOTE = 0xe745, ICON_CALCULATOR = 0xea5f, ICON_CUBE = 0xf720, ICON_VIEW_3D = 0xe9fe,
    ICON_PLAY_CIRCLE = 0xe038, ICON_MOVIE = 0xe02c, ICON_SETTINGS = 0xe8b8, ICON_MONITORING = 0xf190,
    ICON_SCHOOL = 0xe80c, ICON_SEARCH = 0xe8b6, ICON_WIFI = 0xe63e, ICON_VOLUME = 0xe050,
    ICON_BATTERY = 0xe1a4, ICON_MINIMIZE = 0xe931, ICON_MAXIMIZE = 0xe3c1, ICON_CLOSE = 0xe14c,
    ICON_RESTORE = 0xe3e0, ICON_GRID = 0xe9b0, ICON_POWER = 0xe8ac, ICON_PERSON = 0xe7fd,
    ICON_HOME = 0xe88a, ICON_BACK = 0xe5c4, ICON_FORWARD = 0xe5c8, ICON_UP = 0xe5d8,
    ICON_CHEVRON_RIGHT = 0xe409, ICON_CHEVRON_UP = 0xe316, ICON_NOTIFICATIONS = 0xe7f4,
    ICON_CHAT = 0xe0b7, ICON_IMAGE = 0xe251, ICON_MUSIC = 0xe3a1, ICON_DESKTOP = 0xe30c,
    ICON_APPS = 0xe5c3, ICON_INFO = 0xe88e, ICON_MEMORY = 0xe322, ICON_SPEED = 0xe9e4,
    ICON_SAVE = 0xe161, ICON_ADD = 0xe145, ICON_REFRESH = 0xe5d5, ICON_DELETE = 0xe872,
    ICON_COPY = 0xe14d, ICON_LOCK = 0xe88d, ICON_LANGUAGE = 0xe894, ICON_STORAGE = 0xe1db,
    ICON_BOARD = 0xe30d, ICON_GAMES = 0xea28, ICON_PALETTE = 0xe3b7, ICON_BRUSH = 0xe3ae,
    ICON_PHOTOS = 0xe413, ICON_SCHEDULE = 0xe192, ICON_CALENDAR = 0xebcc, ICON_VIDEOCAM = 0xe04b, ICON_PAUSE = 0xe034, ICON_PLAY = 0xe037,
    ICON_NEXT = 0xe044, ICON_PREVIOUS = 0xe045, ICON_CHECK = 0xe5ca, ICON_EXPAND = 0xe5cf,
};

/* ---- 2D renderer -------------------------------------------------------- */
#define UI_CLIP_DEPTH 16
typedef struct ui_gfx {
    rl_commands commands;
    rl_image target;
    uint32_t width, height;
    float *vertices;
    size_t vertex_count, vertex_capacity;
    int batch_kind;
    rl_image batch_texture;
    ui_rect clips[UI_CLIP_DEPTH];
    int clip_depth;
    float offset_x, offset_y;
} ui_gfx;

int ui_gfx_init(ui_gfx *g);
void ui_gfx_begin(ui_gfx *g, rl_image target, uint32_t width, uint32_t height, int clear, uint32_t clear_color);
/* Flushes geometry; `submit` sends the command buffer to the GPU. */
void ui_gfx_end(ui_gfx *g);
void ui_gfx_flush(ui_gfx *g);
void ui_clip_push(ui_gfx *g, float x, float y, float w, float h);
void ui_clip_pop(ui_gfx *g);

void ui_fill(ui_gfx *g, float x, float y, float w, float h, uint32_t color);
void ui_round(ui_gfx *g, float x, float y, float w, float h, float radius, uint32_t color);
void ui_shadow(ui_gfx *g, float x, float y, float w, float h, float radius, float blur, uint32_t color);
void ui_border(ui_gfx *g, float x, float y, float w, float h, float thickness, uint32_t color);
void ui_circle(ui_gfx *g, float cx, float cy, float radius, uint32_t color);
void ui_gradient(ui_gfx *g, float x, float y, float w, float h, uint32_t top, uint32_t bottom);
void ui_line(ui_gfx *g, float x0, float y0, float x1, float y1, float thickness, uint32_t color);
float ui_text(ui_gfx *g, const ui_font *font, float x, float y, uint32_t color, const char *utf8);
float ui_text_n(ui_gfx *g, const ui_font *font, float x, float y, uint32_t color, const char *utf8, size_t bytes);
/* Text aligned inside a box: align 0 left, 1 centre, 2 right; vertically centred. */
void ui_text_box(ui_gfx *g, const ui_font *font, ui_rect box, int align, uint32_t color, const char *utf8);
void ui_glyph_draw(ui_gfx *g, const ui_font *font, uint32_t codepoint, float x, float y, uint32_t color);
/* Icon centred in a box. */
void ui_icon(ui_gfx *g, const ui_font *icons, uint32_t codepoint, ui_rect box, uint32_t color);
void ui_image(ui_gfx *g, rl_image image, float image_width, float image_height,
              ui_rect source, ui_rect destination, uint32_t tint);

/* ---- application framework --------------------------------------------- */
typedef struct ui_app ui_app;
typedef void (*ui_draw_fn)(ui_app *app, ui_gfx *g);
typedef void (*ui_event_fn)(ui_app *app, const emuru_event *event);

struct ui_app {
    emuru_window window;
    uint32_t width, height;
    rl_image_info content;
    uint32_t capacity_width, capacity_height;
    ui_gfx gfx;
    int running, dirty, animating, focused;
    int hidden;                  /* compositor says nothing of this window is visible */
    uint64_t redraw_interval_us; /* periodic redraw (e.g. caret blink); 0 = none */
    /* pointer state */
    int mouse_x, mouse_y, mouse_down, mouse_pressed, mouse_released, right_pressed;
    int wheel;
    uint32_t modifiers;
    uint64_t last_click_us;
    int last_click_x, last_click_y;
    int double_click;
    uint64_t double_click_us;    /* Settings > Input, default 450 ms */
    int single_click;            /* single click/tap opens items (touchpads) */
    /* immediate-mode widget state */
    uintptr_t hot, active, keyboard_focus;
    uint32_t typed[32];
    int typed_count;
    uint32_t key_pressed;
    uint64_t frame_us, last_frame_us;
    ui_draw_fn draw;
    ui_event_fn event;
    /* Optional: checks for outside work (pipe output, files) every
     * poll_interval_us without drawing; returning nonzero requests a redraw.
     * Cheaper than a redraw_interval for apps that wait on something. */
    int (*poll)(ui_app *app);
    uint64_t poll_interval_us, last_poll_us;
    void *user;
};

int ui_app_init(ui_app *app, const char *title, uint32_t width, uint32_t height,
                uint32_t min_width, uint32_t min_height, uint32_t flags);
void ui_app_run(ui_app *app);
void ui_app_redraw(ui_app *app);
int ui_inside(const ui_app *app, ui_rect r);

/* ---- widgets (immediate mode) ------------------------------------------ */
int ui_button(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, const char *label, int primary);
int ui_icon_button(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, uint32_t icon, uint32_t color);
/* Single-line text field; returns 1 when Enter was pressed. */
int ui_text_field(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect r, char *text, size_t capacity,
                  const char *placeholder);
int ui_scrollbar(ui_app *app, ui_gfx *g, uintptr_t id, ui_rect track, float *offset, float content, float view);

/* ---- clipboard and line editing (shared by every app) ------------------- */
/* The clipboard is one file every app reads and writes. get returns a malloc'd
 * copy (caller frees) or 0 when empty. */
/* The user's home ($HOME, set by init from the session: /home/<owner> with
 * auto-login, /home/system before setup). Personal files live under it;
 * machine-wide coordination files (desktop settings, notifications,
 * clipboard, rice choice) stay in /home/system. */
const char *ui_home(void);
void ui_home_path(char *out, size_t size, const char *relative);
int ui_clipboard_put(const char *data, size_t n);
/* Posts a notification every desktop shows as a toast (one small file in
 * /home/system/.notifications; the desktop removes it once shown). Needs the
 * files-write grant. Returns 0 on success. */
int ui_notify(const char *app, const char *title, const char *body);
/* Reads a system picture (EIMG or QOI, by its header; image.c) into a new
 * sampled, CPU-visible BGRA8 image and uploads it. `trailer` receives bytes
 * stored after EIMG pixels (cursor hotspots). Sides above max_side are
 * refused. Returns 0, or -1 with *out zeroed. */
int ui_image_read(const char *path, rl_image_info *out, void *trailer, size_t trailer_len, uint32_t max_side);
char *ui_clipboard_get(size_t *n);
/* Applies this frame's keys to a focused single-line field: typing at the
 * caret, Backspace/Delete, Left/Right/Home/End, Ctrl+Left/Right by word,
 * Ctrl+A select all, Ctrl+C/X/V (no copy out of secret fields), Ctrl+U/W.
 * `click_x` >= 0 places the caret at that offset into the shown text (whose
 * glyphs are `font`; secret text is drawn as one 3-byte dot per character).
 * Returns the caret's byte offset; *all is set while everything is selected. */
size_t ui_line_edit(ui_app *app, uintptr_t id, char *text, size_t capacity, int secret,
                    const ui_font *font, float click_x, int *all);

#endif
