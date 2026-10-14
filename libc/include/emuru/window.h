/* Window objects. An application creates a window, renders into a Rayleigh
 * image (on the GPU), attaches that image as the window's content and
 * presents. The desktop compositor owns placement, focus and decorations and
 * delivers input and resize events back to the owning application. */
#ifndef EMURU_WINDOW_H
#define EMURU_WINDOW_H
#include <stdint.h>

typedef uint32_t emuru_window;

enum { EMURU_WINDOW_RESIZABLE = 1, EMURU_WINDOW_UNDECORATED = 2, EMURU_WINDOW_TRANSPARENT = 4 };
enum {
    EMURU_EVENT_KEY = 1, EMURU_EVENT_MOTION = 2, EMURU_EVENT_BUTTON = 3, EMURU_EVENT_WHEEL = 4,
    EMURU_EVENT_RESIZE = 5, EMURU_EVENT_CLOSE = 6, EMURU_EVENT_FOCUS = 7,
    EMURU_EVENT_VISIBLE = 8,   /* value 0: window is hidden/covered, stop animating */
};
enum { EMURU_MOD_SHIFT = 1, EMURU_MOD_CTRL = 2, EMURU_MOD_ALT = 4, EMURU_MOD_META = 8, EMURU_MOD_CAPS = 16 };
enum { EMURU_BUTTON_LEFT = 1, EMURU_BUTTON_RIGHT = 2, EMURU_BUTTON_MIDDLE = 3 };

/* Key codes (Linux evdev numbering, as reported by keyboards). */
enum {
    EMURU_KEY_ESC = 1, EMURU_KEY_BACKSPACE = 14, EMURU_KEY_TAB = 15, EMURU_KEY_ENTER = 28,
    EMURU_KEY_LEFTCTRL = 29, EMURU_KEY_LEFTSHIFT = 42, EMURU_KEY_RIGHTSHIFT = 54,
    EMURU_KEY_LEFTALT = 56, EMURU_KEY_SPACE = 57, EMURU_KEY_CAPSLOCK = 58,
    EMURU_KEY_F1 = 59, EMURU_KEY_F4 = 62, EMURU_KEY_F5 = 63, EMURU_KEY_F11 = 87, EMURU_KEY_F12 = 88,
    EMURU_KEY_KPENTER = 96, EMURU_KEY_RIGHTCTRL = 97, EMURU_KEY_RIGHTALT = 100,
    EMURU_KEY_HOME = 102, EMURU_KEY_UP = 103, EMURU_KEY_PAGEUP = 104, EMURU_KEY_LEFT = 105,
    EMURU_KEY_RIGHT = 106, EMURU_KEY_END = 107, EMURU_KEY_DOWN = 108, EMURU_KEY_PAGEDOWN = 109,
    EMURU_KEY_INSERT = 110, EMURU_KEY_DELETE = 111, EMURU_KEY_LEFTMETA = 125, EMURU_KEY_RIGHTMETA = 126,
};

typedef struct {
    uint32_t kind, window;
    int32_t x, y;       /* pointer position (window-relative) or new size */
    uint32_t code;      /* key code or button */
    int32_t value;      /* 1 press, 0 release, 2 repeat; wheel delta; focus state */
    uint32_t modifiers;
    uint32_t text;      /* Unicode scalar produced by a key press, or 0 */
} emuru_event;

typedef struct {
    uint32_t window, flags;
    uint64_t owner;
    uint32_t image, content_width, content_height, width, height, min_width, min_height;
    uint32_t image_width, image_height, reserved;
    uint64_t serial;
    char title[64];
} emuru_window_info;

emuru_window emuru_window_create(const char *title, uint32_t width, uint32_t height,
                                 uint32_t min_width, uint32_t min_height, uint32_t flags);
int emuru_window_destroy(emuru_window window);
int emuru_window_set_title(emuru_window window, const char *title);
int emuru_window_attach(emuru_window window, uint32_t image, uint32_t width, uint32_t height);
int emuru_window_present(emuru_window window);
/* Returns 1 with an event, 0 on timeout (timeout_us = 0 polls). */
int emuru_window_next_event(emuru_event *event, uint64_t timeout_us);
int emuru_window_info_get(emuru_window window, emuru_window_info *info);

/* Compositor protocol (desktop only). */
typedef struct {
    uint16_t kind, code;
    int32_t value, x, y;
    uint32_t modifiers, reserved;
    uint64_t time_us;
} emuru_input_event;
enum { EMURU_INPUT_KEY = 1, EMURU_INPUT_POINTER = 2, EMURU_INPUT_BUTTON = 3, EMURU_INPUT_WHEEL = 4 };
int emuru_compositor_claim(void);
int emuru_compositor_list(emuru_window_info *windows, int capacity);
int emuru_compositor_post(emuru_window window, const emuru_event *event);
int emuru_compositor_configure(emuru_window window, uint32_t width, uint32_t height, int focused);
int emuru_compositor_wait_input(emuru_input_event *events, int capacity, uint64_t timeout_us);

/* US keyboard translation: Unicode scalar for a key code + modifiers, or 0. */
uint32_t emuru_key_text(uint32_t code, uint32_t modifiers);

#endif
