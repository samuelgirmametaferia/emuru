/* desk — the contract every rice uses (docs/desktop.md).
 *
 * A rice owns its look. Behaviour the user should be able to rely on in any
 * rice lives here, so it is identical everywhere:
 *   - the app registry, where apps declare their own name, icon and grants;
 *   - desktop settings (wallpaper, widgets, workspaces, cursor, pointer);
 *   - power and session actions through the ark broker;
 *   - the lock screen's password check;
 *   - context/power menus (model, layout, hit testing; drawn with the
 *     rice's own style tokens).
 */
#ifndef EMURU_DESK_H
#define EMURU_DESK_H
#include "ui.h"
#include <stdint.h>
#include <emuru/object.h>

/* ---- app registry ------------------------------------------------------- */
#define DESK_MAX_APPS 32
typedef struct {
    char name[32];          /* "Terminal" */
    char command[24];       /* "terminal" (palette / search keyword) */
    char exec[64];          /* "/system/apps/terminal" */
    char description[96];
    char category[16];      /* system, files, create, media, learn, utility */
    char keywords[64];
    uint32_t icon;          /* codepoint in the shared icon font */
    uint32_t color;         /* tile colour the app asked for (ARGB) */
    unsigned grants;        /* EMURU_GRANT_* the app declares it needs */
    char opens[96];         /* file extensions it opens: "txt,md,*" (* = any other file) */
} desk_app;

/* Reads /system/apps/<name>.app manifests, sorted by name. */
int desk_apps_load(desk_app *out, int max);
/* Icon font codepoint for a name used in manifests ("terminal", "folder"). */
uint32_t desk_icon_named(const char *name);
/* The app that declared it opens this file's extension (case-insensitive),
 * else the one that declared "*", else -1. */
int desk_app_for(const char *path, const desk_app *apps, int count);
/* 1 when a comma-separated list ("txt,md,*") holds `word`, ignoring case. */
int desk_list_has(const char *list, const char *word);
/* Opens a file with the app that declared it; returns the pid or < 0. */
long desk_open_file(const char *path, emuru_process *out);
/* Search-box editing for launchers: printable keys append, Backspace deletes,
 * Ctrl+A selects all (the next key replaces it), Ctrl+V pastes, Ctrl+C copies,
 * Ctrl+U clears, Ctrl+W / Ctrl+Backspace delete a word. Returns 1 when the key
 * was a text edit (the caller resets its selection), 0 to let it handle it. */
int desk_query_edit(char *query, size_t capacity, uint32_t code, uint32_t modifiers);
/* Launches an app with the grants it declared. Returns the pid or < 0. */
long desk_launch(const desk_app *app, const char *arguments, emuru_process *out);

/* ---- settings ----------------------------------------------------------- */
enum {
    DESK_W_CLOCK = 1 << 0,   /* large clock and date */
    DESK_W_STATS = 1 << 1,   /* cpu / memory / uptime readout */
    DESK_W_KEYS = 1 << 2,    /* shortcut legend */
    DESK_W_HERO = 1 << 3,    /* the rice's signature art (Lupine's wolf) */
    DESK_W_MEDIA = 1 << 4,   /* now playing */
    DESK_W_BAR_STATS = 1 << 5, /* live counters in the top bar */
};
typedef struct {
    char wallpaper[128];     /* path or "" for the rice's own */
    unsigned widgets;        /* DESK_W_* */
    int workspaces;          /* 0 = dynamic (grow on demand), else fixed 1..9 */
    int cursor_dark;         /* dark cursor theme */
    int tap_to_click;        /* single tap/click activates icons and dock items */
    int double_click_ms;     /* 150..900 */
    uint64_t stamp;          /* content hash, changes when the file changes */
} desk_settings;

#define DESK_SETTINGS_PATH "/home/system/.config/desktop.ini"
/* Widgets every rice shows until the user chooses (a rice draws only those
 * it offers). One default, so Settings and every rice agree. */
#define DESK_WIDGETS_DEFAULT (DESK_W_CLOCK | DESK_W_STATS | DESK_W_KEYS)
/* `widgets_default` 0 means DESK_WIDGETS_DEFAULT. */
void desk_settings_load(desk_settings *s, unsigned widgets_default);
int desk_settings_save(const desk_settings *s);
/* Re-reads at most every 1.5 s; returns 1 if anything changed. */
int desk_settings_poll(desk_settings *s, unsigned widgets_default, uint64_t now_us);
const char *desk_cursor_path(const desk_settings *s);

/* ---- taps ---------------------------------------------------------------- */
/* With single-click activation, a double tap would activate twice (open a
 * folder, then whatever is under the second tap; or open then minimise a dock
 * item). desk_tap returns 1 for a press that should act, 0 for the second tap
 * of a double tap on the same target, which is swallowed. */
typedef struct { int target; uint64_t at_us; int x, y; } desk_tapper;
int desk_tap(desk_tapper *t, int target, int x, int y, uint64_t now_us, int double_click_ms);

/* ---- notifications -------------------------------------------------------- */
/* Apps post with ui_notify(); the shell with `notify`. A desktop calls this
 * every frame: it looks in the inbox at most every 400 ms and, when `idle`
 * (no toast showing), hands back the oldest note and removes it, so a burst
 * is shown one after another rather than overwritten. */
#define DESK_NOTIFY_DIR "/home/system/.notifications"
typedef struct { char title[64]; char body[160]; char app[32]; } desk_note;
int desk_notify_poll(desk_note *out, int idle, uint64_t now_us);

/* ---- screenshots ------------------------------------------------------------ */
/* Only the desktop owns the display, so only it can read the screen back.
 * Print Screen asks it; so does the `screenshot` command, through a request
 * file the desktop polls (it cannot read pixels itself). The desktop renders
 * one frame into desk_capture_target() instead of presenting it, then
 * desk_capture_save() downloads it, writes ~/Pictures/screenshot-*.ppm and
 * records the path in DESK_CAPTURE_DONE. */
#define DESK_CAPTURE_REQUEST "/home/system/.config/screenshot.request"
/* The desktop writes the saved picture's path here (it lands in the
 * desktop user's ~/Pictures, which a requester may not be able to guess). */
#define DESK_CAPTURE_DONE "/home/system/.config/screenshot.done"
int desk_capture_requested(uint64_t now_us);
rl_image desk_capture_target(uint32_t width, uint32_t height);
int desk_capture_save(char *path, size_t size);

/* ---- power and session -------------------------------------------------- */
enum { DESK_POWER_OFF = 1, DESK_POWER_REBOOT = 2 };
/* Asks the broker; `why` receives its answer when it says no. */
int desk_power(int action, char *why, size_t size);
/* The human this desktop acts for ("system" before first-boot setup). */
const char *desk_user(void);
/* Verifies the user's password with the broker (lock screen). 0 = correct. */
int desk_unlock(const char *password, char *why, size_t size);

/* ---- menus -------------------------------------------------------------- */
typedef struct {
    uint32_t bg, border, text, dim, hover, accent, shadow;
    float radius, row_h, pad;
    ui_font *font, *small, *icons;
    int backdrop;      /* the lock screen's background is already drawn */
} desk_style;

typedef struct {
    char label[48];
    char hint[24];
    uint32_t icon;
    int id;
    int enabled;
    int separator;   /* draws a rule above this item */
    int checked;
} desk_item;

#define DESK_MENU_ITEMS 24
typedef struct {
    int open;
    float x, y, w, h;
    int count, hover;
    desk_item items[DESK_MENU_ITEMS];
    char title[48];
} desk_menu;

void desk_menu_clear(desk_menu *m);
desk_item *desk_menu_add(desk_menu *m, int id, const char *label, uint32_t icon, const char *hint);
/* Opens at (x, y), flipped to stay on a screen of the given size. */
void desk_menu_show(desk_menu *m, float x, float y, float screen_w, float screen_h, const desk_style *st);
void desk_menu_draw(ui_gfx *g, desk_menu *m, int mx, int my, const desk_style *st);
/* Returns the chosen item id, -1 for a click outside (menu closes), or -2
 * when the click is inside but not on an enabled item. */
int desk_menu_click(desk_menu *m, int mx, int my);
/* Keyboard: Up/Down move, Enter returns the id, Esc closes (-1). Else -2. */
int desk_menu_key(desk_menu *m, uint32_t code);

/* ---- standard desktop menus ---------------------------------------------
 * The pages every rice offers, identical everywhere: right-click on the
 * desktop (main), its Widgets / Wallpaper / Rice pages, and the power menu.
 * Item ids are >= DESK_ID_BASE so a rice's own menus can use smaller ids. */
enum { DESK_PAGE_MAIN, DESK_PAGE_WIDGETS, DESK_PAGE_WALLPAPER, DESK_PAGE_RICE, DESK_PAGE_POWER };
#define DESK_ID_BASE 1000
typedef struct {
    const char *rice;          /* "lupine" */
    const char *own_wallpaper; /* label for "the rice's own background" */
    unsigned widgets_offered;  /* DESK_W_* this rice can show */
    const char *hero_label;    /* label for DESK_W_HERO, or 0 */
} desk_rice_info;

void desk_menu_page(desk_menu *m, int page, const desk_app *apps, int app_count, const desk_settings *s,
                    const desk_rice_info *rice);

enum { DESK_ACT_NONE, DESK_ACT_LAUNCH, DESK_ACT_SETTINGS, DESK_ACT_LOCK, DESK_ACT_PAGE, DESK_ACT_MESSAGE };
typedef struct {
    int kind;
    int app;          /* DESK_ACT_LAUNCH */
    int page;         /* DESK_ACT_PAGE: reopen at the same place with this page */
    char text[160];   /* DESK_ACT_MESSAGE: show as a toast */
} desk_action;
/* Performs a standard item (saves settings, switches rice, powers off...)
 * and says what the rice should do next. Returns 0 if `id` is not ours. */
int desk_menu_act(int id, desk_settings *s, const desk_app *apps, int app_count, desk_action *out);

/* ---- live wallpaper: the GPU galaxy ------------------------------------- */
/* One star field per process, built on first use (needs the VirGL backend:
 * returns 0 in software). Draws into [x,y,w,h] of a target whose full size
 * is target_w x target_h. A wallpaper setting of "live:galaxy" selects it. */
typedef struct desk_galaxy desk_galaxy;
desk_galaxy *desk_galaxy_create(void);
int desk_galaxy_points(void);
void desk_galaxy_draw(desk_galaxy *gx, ui_gfx *g, float x, float y, float w, float h, float target_w, float target_h,
                      float time_s, float yaw, float tilt, float zoom);
#define DESK_LIVE_GALAXY "live:galaxy"
#define DESK_LIVE_AURORA "live:aurora"
/* Live wallpapers ("live:galaxy", "live:aurora"; aurora.c): draws the one
 * `wallpaper` names into [x,y,w,h] of a target_w x target_h target and
 * returns 1; returns 0 for an ordinary wallpaper or when the GPU cannot run
 * it (software rendering). Resources are built on first use. */
int desk_live_is(const char *wallpaper);
int desk_live_draw(const char *wallpaper, ui_gfx *g, float x, float y, float w, float h, float target_w,
                   float target_h, uint64_t now_us);

/* ---- session -------------------------------------------------------------- */
/* Ctrl+Shift+F12 in any desktop asks init for the text tty (the same request
 * `desktop stop` writes). Feed every key; returns 1 when it was that chord. */
int desk_session_key(uint32_t code, uint32_t modifiers, int value);

/* ---- boot title ------------------------------------------------------------ */
/* The first desktop of each boot plays the title: "This is Emuru" rises from
 * black (Emuru white, a band of light sweeps across), Emuru blooms violet,
 * then the wordmark "emuru" over "the future." as the desktop fades in.
 * init marks that first desktop (EMURU_INTRO=1); any key or click skips. */
typedef struct { int active; uint64_t start_us; } desk_intro;
void desk_intro_start(desk_intro *intro);
/* Draws over the finished frame; returns 1 while it plays (keep redrawing). */
int desk_intro_draw(desk_intro *intro, ui_gfx *g, float w, float h, uint64_t now_us);
/* Feed every input event: returns 1 while the title owns input (a key press
 * or click skips to its fade). */
int desk_intro_input(desk_intro *intro, const emuru_input_event *e);

/* ---- lock screen -------------------------------------------------------- */
typedef struct {
    int locked;
    char password[64];
    char message[96];
    uint64_t shake_until;
} desk_lock;
/* Feeds a key press; returns 1 when the screen unlocked. */
int desk_lock_key(desk_lock *l, uint32_t code, uint32_t text);
void desk_lock_draw(ui_gfx *g, desk_lock *l, float w, float h, const desk_style *st, ui_font *clock_font,
                    uint64_t now_us);

#endif
