#include <emuru/window.h>
#include <emuru/syscall.h>
#include <string.h>

enum { WIN_CREATE = 1, WIN_DESTROY, WIN_SET_TITLE, WIN_ATTACH, WIN_PRESENT, WIN_NEXT_EVENT, WIN_INFO,
       WM_CLAIM = 16, WM_LIST, WM_POST, WM_CONFIGURE, WM_WAIT_INPUT };

emuru_window emuru_window_create(const char *title, uint32_t width, uint32_t height,
                                 uint32_t min_width, uint32_t min_height, uint32_t flags) {
    struct { char title[64]; uint32_t width, height, min_width, min_height, flags, reserved; } r;
    memset(&r, 0, sizeof(r));
    strncpy(r.title, title, 63);
    r.width = width; r.height = height; r.min_width = min_width; r.min_height = min_height; r.flags = flags;
    long id = emuru_call(SYS_WINDOW, WIN_CREATE, 0, &r, sizeof(r));
    return id < 0 ? 0 : (emuru_window)id;
}
int emuru_window_destroy(emuru_window w) { return emuru_call(SYS_WINDOW, WIN_DESTROY, w, 0, 0) < 0 ? -1 : 0; }
int emuru_window_set_title(emuru_window w, const char *title) {
    struct { uint32_t window, reserved; char title[64]; } r;
    memset(&r, 0, sizeof(r));
    r.window = w;
    strncpy(r.title, title, 63);
    return emuru_call(SYS_WINDOW, WIN_SET_TITLE, 0, &r, sizeof(r)) < 0 ? -1 : 0;
}
int emuru_window_attach(emuru_window w, uint32_t image, uint32_t width, uint32_t height) {
    struct { uint32_t window, image, width, height; } r = { w, image, width, height };
    return emuru_call(SYS_WINDOW, WIN_ATTACH, 0, &r, sizeof(r)) < 0 ? -1 : 0;
}
int emuru_window_present(emuru_window w) { return emuru_call(SYS_WINDOW, WIN_PRESENT, w, 0, 0) < 0 ? -1 : 0; }
int emuru_window_next_event(emuru_event *e, uint64_t timeout_us) {
    long r = emuru_call(SYS_WINDOW, WIN_NEXT_EVENT, timeout_us, e, sizeof(*e));
    return r == 1 ? 1 : 0;
}
int emuru_window_info_get(emuru_window w, emuru_window_info *info) {
    return emuru_call(SYS_WINDOW, WIN_INFO, w, info, sizeof(*info)) < 0 ? -1 : 0;
}
int emuru_compositor_claim(void) { return emuru_call(SYS_WINDOW, WM_CLAIM, 0, 0, 0) < 0 ? -1 : 0; }
int emuru_compositor_list(emuru_window_info *windows, int capacity) {
    long r = emuru_call(SYS_WINDOW, WM_LIST, 0, windows, (uint64_t)capacity * sizeof(*windows));
    return r < 0 ? -1 : (int)r;
}
int emuru_compositor_post(emuru_window w, const emuru_event *event) {
    struct { uint32_t window, reserved; emuru_event event; } r;
    r.window = w; r.reserved = 0; r.event = *event;
    return emuru_call(SYS_WINDOW, WM_POST, 0, &r, sizeof(r)) < 0 ? -1 : 0;
}
int emuru_compositor_configure(emuru_window w, uint32_t width, uint32_t height, int focused) {
    struct { uint32_t window, width, height, focused; } r = { w, width, height, (uint32_t)focused };
    return emuru_call(SYS_WINDOW, WM_CONFIGURE, 0, &r, sizeof(r)) < 0 ? -1 : 0;
}
int emuru_compositor_wait_input(emuru_input_event *events, int capacity, uint64_t timeout_us) {
    long r = emuru_call(SYS_WINDOW, WM_WAIT_INPUT, timeout_us, events, (uint64_t)capacity * sizeof(*events));
    return r < 0 ? 0 : (int)r;
}

uint32_t emuru_key_text(uint32_t code, uint32_t modifiers) {
    static const char lower[128] =
        "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`" "\0" "\\zxcvbnm,./" "\0*\0 ";
    static const char upper[128] =
        "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~" "\0" "|ZXCVBNM<>?" "\0*\0 ";
    if (modifiers & (EMURU_MOD_CTRL | EMURU_MOD_ALT | EMURU_MOD_META)) return 0;
    if (code >= 58) return 0;
    int shift = (modifiers & EMURU_MOD_SHIFT) != 0;
    char c = shift ? upper[code] : lower[code];
    if ((modifiers & EMURU_MOD_CAPS) && ((c | 32) >= 'a' && (c | 32) <= 'z')) c ^= 32;
    return (uint32_t)(unsigned char)c;
}
