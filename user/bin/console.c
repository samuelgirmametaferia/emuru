/* console - text-mode terminal for machines without a GPU compositor.
 *
 * It is a VT100/ANSI terminal emulator that draws with the kernel's 2D
 * display commands and runs /system/bin/sh, the exact shell every graphical
 * terminal runs. It owns the keyboard (the input capability) and delegates to
 * the shell only the files, launcher and ark capabilities; if the shell exits
 * a new one is started, so this machine never loses its prompt.
 *
 * Run by the kernel as the first process when no graphics backend exists, and
 * once at boot under `--smoke` to prove the display path. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include <emuru/ark.h>
#include <emuru/window.h>

#define DISPLAY_MAGIC 0x49554d45u
#define OP_CLEAR 1
#define OP_FILL 2
#define OP_TEXT 6
#define TEXT_TRANSPARENT 1
#define CELL_W 16
#define CELL_H 34
#define MARGIN_X 12
#define MARGIN_Y 10
#define MAX_COLS 160
#define MAX_ROWS 60
#define SCROLLBACK 400
#define DISPLAY_BYTES 65536
#define MAX_COMMANDS 1400
#define PAYLOAD_BYTES 32768

typedef struct __attribute__((packed)) { uint32_t magic; uint16_t version, command_count; uint32_t total_length, frame_id; } display_header;
typedef struct __attribute__((packed)) {
    uint16_t opcode, flags;
    int32_t x, y;
    uint32_t w, h, color0, color1, payload_offset, payload_length;
    uint16_t radius;
    uint8_t scale, reserved;
} display_command;

typedef struct { uint8_t ch; uint8_t fg; uint8_t bg; } cell_t;

static cell_t lines[SCROLLBACK][MAX_COLS];
static int line_len[SCROLLBACK];
static int head, count = 1;           /* ring of SCROLLBACK lines */
static int cursor_x;
static int cols = 80, rows = 23;
static int scroll;
static uint8_t cur_fg = 7, cur_bg = 0;
static int bold, inverse;
static int esc_state, esc_len;
static char esc_buf[48];
static int dirty = 1;

static const uint32_t palette[16] = {
    0x0b0f14, 0xff6b6b, 0x87d96c, 0xf0c674, 0x7aa2f7, 0xbb9af7, 0x5ccfe6, 0xdce3ea,
    0x4b5563, 0xff8f8f, 0xa6e88b, 0xffd98a, 0x9db8ff, 0xd0b4ff, 0x8fe3f3, 0xffffff,
};

static uint32_t color_of(uint8_t index) {
    if (index < 16) return palette[index];
    if (index < 232) {
        int i = index - 16, r = i / 36, g = i / 6 % 6, b = i % 6;
        return (uint32_t)((r ? 55 + r * 40 : 0) << 16 | (g ? 55 + g * 40 : 0) << 8 | (b ? 55 + b * 40 : 0));
    }
    uint32_t v = (uint32_t)(8 + (index - 232) * 10);
    return v << 16 | v << 8 | v;
}

static int idx(int n) { return (head + n) % SCROLLBACK; }

static void new_line(void) {
    if (count < SCROLLBACK) count++;
    else head = (head + 1) % SCROLLBACK;
    int i = idx(count - 1);
    line_len[i] = 0;
    memset(lines[i], 0, sizeof(lines[i]));
    cursor_x = 0;
}

static void clear_all(void) {
    head = 0;
    count = 1;
    line_len[0] = 0;
    memset(lines[0], 0, sizeof(lines[0]));
    cursor_x = 0;
    scroll = 0;
}

static void put_char(uint8_t ch) {
    if (cursor_x >= cols) new_line();
    int i = idx(count - 1);
    while (line_len[i] < cursor_x) { lines[i][line_len[i]] = (cell_t){ ' ', 7, 0 }; line_len[i]++; }
    uint8_t fg = cur_fg + (bold && cur_fg < 8 ? 8 : 0);
    lines[i][cursor_x] = inverse ? (cell_t){ ch, cur_bg, fg } : (cell_t){ ch, fg, cur_bg };
    if (cursor_x >= line_len[i]) line_len[i] = cursor_x + 1;
    cursor_x++;
}

static void apply_sgr(void) {
    int params[8], n = 0;
    char *p = esc_buf;
    if (!esc_len) params[n++] = 0;
    while (*p && n < 8) {
        params[n++] = atoi(p);
        while (*p && *p != ';') ++p;
        if (*p == ';') ++p;
    }
    for (int k = 0; k < n; ++k) {
        int v = params[k];
        if (v == 0) { cur_fg = 7; cur_bg = 0; bold = inverse = 0; }
        else if (v == 1) bold = 1;
        else if (v == 2 || v == 22) bold = 0;
        else if (v == 7) inverse = 1;
        else if (v == 27) inverse = 0;
        else if (v >= 30 && v <= 37) cur_fg = (uint8_t)(v - 30);
        else if (v == 39) cur_fg = 7;
        else if (v >= 40 && v <= 47) cur_bg = (uint8_t)(v - 40);
        else if (v == 49) cur_bg = 0;
        else if (v >= 90 && v <= 97) cur_fg = (uint8_t)(v - 90 + 8);
        else if (v >= 100 && v <= 107) cur_bg = (uint8_t)(v - 100 + 8);
        else if ((v == 38 || v == 48) && k + 2 < n && params[k + 1] == 5) {
            if (v == 38) cur_fg = (uint8_t)params[k + 2]; else cur_bg = (uint8_t)params[k + 2];
            k += 2;
        }
    }
}

static void csi(char final) {
    int n = atoi(esc_buf);
    if (n <= 0) n = 1;
    int i = idx(count - 1);
    switch (final) {
    case 'm': apply_sgr(); break;
    case 'C': cursor_x += n; if (cursor_x >= cols) cursor_x = cols - 1; break;
    case 'D': cursor_x -= n; if (cursor_x < 0) cursor_x = 0; break;
    case 'G': cursor_x = n - 1; if (cursor_x >= cols) cursor_x = cols - 1; break;
    case 'K': {
        int mode = atoi(esc_buf);
        if (mode == 0 && line_len[i] > cursor_x) line_len[i] = cursor_x;
        if (mode == 2) { line_len[i] = 0; }
        break;
    }
    case 'J': if (atoi(esc_buf) == 2) clear_all(); break;
    case 'H': if (!esc_len || !strcmp(esc_buf, "1;1")) { if (atoi(esc_buf) <= 1) { /* home */ } }
              if (!esc_len) clear_all();
              break;
    default: break;
    }
}

static void emulate(const char *s, size_t n) {
    for (size_t k = 0; k < n; ++k) {
        unsigned char c = (unsigned char)s[k];
        dirty = 1;
        scroll = 0;
        if (esc_state == 1) { esc_state = c == '[' ? 2 : 0; esc_len = 0; esc_buf[0] = 0; continue; }
        if (esc_state == 2) {
            if ((c >= '0' && c <= '9') || c == ';' || c == '?') {
                if (esc_len < (int)sizeof(esc_buf) - 1) { esc_buf[esc_len++] = (char)c; esc_buf[esc_len] = 0; }
            } else {
                csi((char)c);
                esc_state = 0;
            }
            continue;
        }
        if (c == 0x1b) { esc_state = 1; continue; }
        if (c == '\n') { new_line(); continue; }
        if (c == '\r') { cursor_x = 0; continue; }
        if (c == '\b') { if (cursor_x) cursor_x--; continue; }
        if (c == '\t') { do put_char(' '); while (cursor_x % 8 && cursor_x < cols); continue; }
        if (c < 32) continue;
        put_char(c >= 127 ? '?' : c);
    }
}

/* ---- rendering -------------------------------------------------------------- */
static display_command commands[MAX_COMMANDS];
static uint8_t payload[PAYLOAD_BYTES];
static uint8_t frame[DISPLAY_BYTES];
static uint32_t frame_id;
static size_t command_count, payload_length;

static display_command *add(uint16_t opcode) {
    if (command_count >= MAX_COMMANDS) return 0;
    display_command *c = &commands[command_count++];
    memset(c, 0, sizeof(*c));
    c->opcode = opcode;
    return c;
}

static void rect(int x, int y, unsigned w, unsigned h, uint32_t color) {
    display_command *c = add(OP_FILL);
    if (!c) return;
    c->x = x; c->y = y; c->w = w; c->h = h; c->color0 = color;
}

static void text(int x, int y, uint32_t color, const char *s, size_t n) {
    if (!n || payload_length + n > PAYLOAD_BYTES) return;
    display_command *c = add(OP_TEXT);
    if (!c) return;
    c->flags = TEXT_TRANSPARENT;
    c->x = x; c->y = y; c->color0 = color; c->scale = 1;
    c->payload_offset = (uint32_t)payload_length;
    c->payload_length = (uint32_t)n;
    memcpy(payload + payload_length, s, n);
    payload_length += n;
}

static int submit(const emuru_environment *env) {
    size_t cmd_bytes = command_count * sizeof(display_command);
    size_t total = sizeof(display_header) + cmd_bytes + payload_length;
    if (!command_count || total > DISPLAY_BYTES) return 0;
    display_header header = { DISPLAY_MAGIC, 1, (uint16_t)command_count, (uint32_t)total, ++frame_id };
    memcpy(frame, &header, sizeof(header));
    for (size_t i = 0; i < command_count; ++i) {
        display_command c = commands[i];
        if (c.opcode == OP_TEXT) c.payload_offset += (uint32_t)(sizeof(display_header) + cmd_bytes);
        memcpy(frame + sizeof(display_header) + i * sizeof(display_command), &c, sizeof(c));
    }
    memcpy(frame + sizeof(display_header) + cmd_bytes, payload, payload_length);
    return emuru_syscall(SYS_DISPLAY_SUBMIT, env->display, 1, 1, frame, total, env->principal) >= 0;
}

/* Rows already on the display. Only rows whose composed cells changed are
 * re-sent, so typing costs one row and a cursor blink costs one cell. */
static cell_t shown[MAX_ROWS][MAX_COLS];
static int shown_len[MAX_ROWS];
static int shown_valid;

static void render(const emuru_environment *env, int show_cursor) {
    static cell_t cur[MAX_COLS];
    command_count = payload_length = 0;
    int max_scroll = count > rows ? count - rows : 0;
    if (scroll > max_scroll) scroll = max_scroll;
    int first = count - rows - scroll;
    if (first < 0) first = 0;
    int cursor_row = scroll ? -1 : count - 1 - first;
    if (!shown_valid) {
        display_command *clear = add(OP_CLEAR);
        clear->color0 = palette[0];
        memset(shown, 0, sizeof(shown));
        for (int r = 0; r < MAX_ROWS; ++r) shown_len[r] = 0;
    }
    for (int r = 0; r < rows; ++r) {
        int len = 0;
        if (first + r < count) {
            int i = idx(first + r);
            len = line_len[i] > cols ? cols : line_len[i];
            memcpy(cur, lines[i], (size_t)len * sizeof(cell_t));
        }
        if (show_cursor && r == cursor_row) {
            int x = cursor_x < cols ? cursor_x : cols - 1;
            while (len <= x) { cur[len] = (cell_t){ ' ', 7, 0 }; ++len; }
            cur[x] = (cell_t){ cur[x].ch ? cur[x].ch : ' ', 0, 15 };
        }
        if (len == shown_len[r] && !memcmp(cur, shown[r], (size_t)len * sizeof(cell_t))) continue;
        int y = MARGIN_Y + r * CELL_H;
        rect(MARGIN_X, y, (unsigned)(cols * CELL_W), CELL_H, palette[0]);
        for (int c = 0; c < len;) {
            uint8_t bg = cur[c].bg;
            int s0 = c;
            while (c < len && cur[c].bg == bg) ++c;
            if (bg) rect(MARGIN_X + s0 * CELL_W, y, (unsigned)((c - s0) * CELL_W), CELL_H, color_of(bg));
        }
        for (int c = 0; c < len;) {
            uint8_t fg = cur[c].fg;
            char run[MAX_COLS];
            int s0 = c, n = 0, visible = 0;
            while (c < len && cur[c].fg == fg) {
                run[n++] = cur[c].ch ? (char)cur[c].ch : ' ';
                if (cur[c].ch > ' ') visible = 1;
                ++c;
            }
            if (visible) text(MARGIN_X + s0 * CELL_W, y + 1, color_of(fg), run, (size_t)n);
        }
        memcpy(shown[r], cur, (size_t)len * sizeof(cell_t));
        shown_len[r] = len;
    }
    shown_valid = 1;
    if (command_count) submit(env);
    dirty = 0;
}

/* ---- shell supervision --------------------------------------------------------- */
typedef struct { emuru_process proc; emuru_pipe input_write; int alive; } session_t;

static int session_alive(uint64_t pid) {
    static emuru_process_info list[128];
    long n = emuru_system_processes(list, 128);
    for (long i = 0; i < n; ++i) if (list[i].pid == pid) return 1;
    return 0;
}

static int start_shell(session_t *s) {
    char tty[24], size[64];
    snprintf(tty, sizeof(tty), "1");
    emuru_setenv("EMURU_TTY", tty);
    snprintf(size, sizeof(size), "%d", cols);
    emuru_setenv("COLUMNS", size);
    snprintf(size, sizeof(size), "%d", rows);
    emuru_setenv("LINES", size);
    emuru_setenv("TERM", "emuru-256color");
    emuru_setenv("HOME", "/home/system");
    emuru_setenv("PWD", "/home/system");
    emuru_setenv("USER", "system");
    char who[128];
    if (emuru_env()->ark && emuru_ark_simple(ARK_AUTOLOGIN, 0, 0, 0, who, sizeof(who)) == 0 && !strncmp(who, "session=", 8)) {
        char *end = strchr(who, '\n');
        if (end) *end = 0;
        emuru_setenv("USER", who + 8);
    }
    emuru_setenv("PATH", "/system/bin:/system/apps");
    emuru_pipe rd, wr;
    if (emuru_pipe_create(&rd, &wr) < 0) return -1;
    unsigned grants = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LAUNCHER | EMURU_GRANT_ARK |
                      EMURU_GRANT_TRACE | EMURU_GRANT_NETWORK | EMURU_GRANT_TOPICS;
    long r = emuru_process_spawn("/system/bin/sh", "", grants, rd, &s->proc);
    emuru_object_close(rd.token);            /* the shell holds its own reader now */
    if (r < 0) { emuru_object_close(wr.token); return -1; }
    s->input_write = wr;
    s->alive = 1;
    return 0;
}

/* The bytes a terminal sends for a key press. */
static size_t key_bytes(uint32_t code, uint32_t mods, char *out) {
    const char *seq = 0;
    switch (code) {
    case EMURU_KEY_ENTER: case EMURU_KEY_KPENTER: seq = "\r"; break;
    case EMURU_KEY_BACKSPACE: seq = "\x7f"; break;
    case EMURU_KEY_TAB: seq = "\t"; break;
    case EMURU_KEY_UP: seq = "\x1b[A"; break;
    case EMURU_KEY_DOWN: seq = "\x1b[B"; break;
    case EMURU_KEY_RIGHT: seq = "\x1b[C"; break;
    case EMURU_KEY_LEFT: seq = "\x1b[D"; break;
    case EMURU_KEY_HOME: seq = "\x1b[H"; break;
    case EMURU_KEY_END: seq = "\x1b[F"; break;
    case EMURU_KEY_DELETE: seq = "\x1b[3~"; break;
    case EMURU_KEY_PAGEUP: scroll += rows / 2; dirty = 1; return 0;
    case EMURU_KEY_PAGEDOWN: scroll -= rows / 2; if (scroll < 0) scroll = 0; dirty = 1; return 0;
    default: break;
    }
    if (seq) { size_t n = strlen(seq); memcpy(out, seq, n); return n; }
    if (mods & EMURU_MOD_CTRL) {
        uint32_t letter = emuru_key_text(code, 0);
        if (letter >= 'a' && letter <= 'z') { out[0] = (char)(letter & 0x1f); return 1; }
        return 0;
    }
    uint32_t ch = emuru_key_text(code, mods);
    if (ch >= 32 && ch < 127) { out[0] = (char)ch; return 1; }
    return 0;
}

int main(void) {
    const emuru_environment *env = emuru_env();
    if (!env->system || !env->display) return 64;
    int width = (int)env->display_width, height = (int)env->display_height;
    if (width <= 0) width = 1280;
    if (height <= 0) height = 800;
    cols = (width - 2 * MARGIN_X) / CELL_W;
    rows = (height - 2 * MARGIN_Y) / CELL_H;
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    if (cols < 20) cols = 20;
    if (rows < 4) rows = 4;
    clear_all();
    emuru_log("console: text-mode terminal %dx%d", cols, rows);
    emulate("\x1b[1;36mEmuru\x1b[0m text console\r\n", strlen("\x1b[1;36mEmuru\x1b[0m text console\r\n"));
    if (env->boot_flags & 1) {
        /* Boot smoke test: prove the display path with one real frame. */
        emulate("\x1b[2mdisplay path ok\x1b[0m\r\n", strlen("\x1b[2mdisplay path ok\x1b[0m\r\n"));
        render(env, 0);
        return 0;
    }
    if (emuru_compositor_claim() < 0) emuru_log("console: input claim refused");
    session_t session = { 0 };
    uint64_t last_exit_us = 0;
    int blink = 0;
    uint64_t next_blink = emuru_time_us() + 500000;
    uint64_t last_render = 0, typing_until = 0;
    for (;;) {
        if (!session.alive) {
            uint64_t now = emuru_time_us();
            if (now - last_exit_us > 500000) {
                if (start_shell(&session) < 0) { emulate("console: cannot start /system/bin/sh\r\n", strlen("console: cannot start /system/bin/sh\r\n")); dirty = 1; last_exit_us = now; }
            }
        }
        int activity = 0;
        /* keyboard -> shell stdin. Key events are the one stream every
         * keyboard driver (PS/2, USB, virtio) feeds; translate them to the
         * bytes a terminal sends. */
        emuru_input_event events[16];
        int got = emuru_compositor_wait_input(events, 16, session.alive ? 2500 : 20000);
        for (int e = 0; e < got; ++e) {
            if (events[e].kind != EMURU_INPUT_KEY || events[e].value == 0) continue;
            activity = 1;
            typing_until = emuru_time_us() + 700000;
            char out[8];
            size_t n = key_bytes(events[e].code, events[e].modifiers, out);
            if (!n) continue;
            scroll = 0;
            for (size_t k = 0; k < n && session.alive;) {
                long w = emuru_pipe_write(session.input_write, out + k, n - k);
                if (w > 0) k += (size_t)w;
                else if (w == EMURU_EAGAIN) emuru_sleep_us(500);
                else break;
            }
        }
        /* shell stdout -> screen */
        if (session.alive) {
            char buf[1024];
            long n;
            int guard = 0;
            while (guard++ < 8 && (n = emuru_pipe_read(session.proc.output, buf, sizeof(buf))) > 0) {
                emulate(buf, (size_t)n);
                activity = 1;
            }
            if (!session_alive(session.proc.pid)) {
                while ((n = emuru_pipe_read(session.proc.output, buf, sizeof(buf))) > 0) emulate(buf, (size_t)n);
                emuru_process_wait(session.proc.pid);
                emuru_process_reap(session.proc.pid);
                emuru_object_close(session.proc.output.token);
                if (session.proc.control) emuru_object_close(session.proc.control);
                emuru_object_close(session.input_write.token);
                session.alive = 0;
                last_exit_us = emuru_time_us();
                emulate("\r\n\x1b[33m[shell exited, restarting]\x1b[0m\r\n", strlen("\r\n\x1b[33m[shell exited, restarting]\x1b[0m\r\n"));
                activity = 1;
            }
        }
        uint64_t now = emuru_time_us();
        if (now >= next_blink) { blink = !blink; next_blink = now + 500000; dirty = 1; }
        if (dirty && now - last_render >= 30000) {
            render(env, blink || activity || typing_until > now);
            last_render = now;
        }
    }
}
