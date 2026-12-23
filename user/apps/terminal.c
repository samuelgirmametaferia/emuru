/* Terminal - a GPU-rendered VT100/ANSI terminal emulator.
 *
 * It is only a terminal: a cell grid with 256/true-colour SGR, cursor and
 * erase sequences, scrollback and mouse selection. Everything typed goes to
 * /system/bin/sh over a pipe and everything the shell prints comes back as
 * terminal bytes - the same shell and the same tools as the text console and
 * as scripts. The shell is started with exactly the authority this terminal
 * was given (files, launcher, ark, GPU, input); it can delegate less, never
 * more.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <emuru/object.h>
#include <emuru/bootstrap.h>
#include "../ui/ui.h"

#define SCROLLBACK 3000
#define MAX_COLS 240

typedef struct { uint32_t ch; uint32_t fg, bg; uint8_t bold; } cell;

static struct {
    cell (*lines)[MAX_COLS];   /* SCROLLBACK rows, heap allocated */
    int line_len[SCROLLBACK];
    int head;            /* index of the oldest line in the ring */
    int count;           /* lines in use (>= 1) */
    int cursor_x;        /* column on the current line */
    int up;              /* rows the cursor sits above the last line (CSI A/B) */
    uint32_t fg, bg;
    int bold, inverse;
    int scroll;          /* lines scrolled back from the bottom */
    /* escape parser */
    int esc_state;
    char esc_buffer[64];
    int esc_length;
} term;

static ui_app app;
static ui_font *mono, *mono_bold, *ui_small;
static int cell_w = 9, cell_h = 18;
static int cols = 80, rows = 24;

/* The sixteen ANSI colours, once for dark themes and once as inks that stay
 * readable (4.5:1 or better) on paper. */
static uint32_t DEFAULT_FG = 0xffcccccc, DEFAULT_BG = 0xff0c0c0c, SELECTED = 0xff35506f;
static const uint32_t *palette16;
static const uint32_t paper16[16] = {
    0xff16191a, 0xffb3261e, 0xff2c6140, 0xff7f5400, 0xff22527e, 0xff6d3f74, 0xff23636b, 0xff4e5553,
    0xff646b68, 0xffb3261e, 0xff2c6140, 0xff7f5400, 0xff22527e, 0xff6d3f74, 0xff23636b, 0xff16191a,
};
static const uint32_t dark16[16] = {
    0xff0c0c0c, 0xffc50f1f, 0xff13a10e, 0xffc19c00, 0xff0037da, 0xff881798, 0xff3a96dd, 0xffcccccc,
    0xff767676, 0xffe74856, 0xff16c60c, 0xfff9f1a5, 0xff3b78ff, 0xffb4009e, 0xff61d6d6, 0xfff2f2f2,
};

/* ---------------------------------------------------------------------------
 * Terminal emulator
 * ------------------------------------------------------------------------- */
/* Absolute count of lines ever started: lets the prompt rewind exactly the
 * wrapped rows a long command occupies. */
static int sel_active, sel_down, sel_al, sel_ac, sel_bl, sel_bc;   /* mouse selection, in (line, column) */

static int line_index(int n) { return (term.head + n) % SCROLLBACK; }
static cell *current_line(void) { return term.lines[line_index(term.count - 1 - term.up)]; }
static int *current_length(void) { return &term.line_len[line_index(term.count - 1 - term.up)]; }

static void new_line(void) {
    /* Above the last line (after CSI A) a newline moves down a row; at the
     * bottom it starts a new one. */
    if (term.up > 0) { term.up--; term.cursor_x = 0; return; }
    if (term.count < SCROLLBACK) term.count++;
    else term.head = (term.head + 1) % SCROLLBACK;
    *current_length() = 0;
    term.cursor_x = 0;
    if (term.scroll) term.scroll++;

}

static void put_char(uint32_t ch) {
    if (term.cursor_x >= cols || term.cursor_x >= MAX_COLS) new_line();
    cell *line = current_line();
    int *length = current_length();
    while (*length < term.cursor_x) { line[*length] = (cell){ ' ', term.fg, term.bg, 0 }; (*length)++; }
    uint32_t fg = term.inverse ? term.bg : term.fg, bg = term.inverse ? term.fg : term.bg;
    line[term.cursor_x] = (cell){ ch, fg, bg, (uint8_t)term.bold };
    term.cursor_x++;
    if (term.cursor_x > *length) *length = term.cursor_x;
}

static uint32_t xterm_color(int n) {
    if (n < 16) return palette16[n];
    if (n < 232) {
        n -= 16;
        int r = n / 36, g = (n / 6) % 6, b = n % 6;
        int levels[6] = { 0, 95, 135, 175, 215, 255 };
        return UI_RGB(levels[r], levels[g], levels[b]);
    }
    int v = 8 + (n - 232) * 10;
    return UI_RGB(v, v, v);
}

static void apply_sgr(void) {
    int params[16], count = 0, value = 0, have = 0;
    for (int i = 0; i <= term.esc_length; ++i) {
        char c = i < term.esc_length ? term.esc_buffer[i] : ';';
        if (isdigit((unsigned char)c)) { value = value * 10 + (c - '0'); have = 1; }
        else if (c == ';') { if (count < 16) params[count++] = have ? value : 0; value = 0; have = 0; }
    }
    if (!count) params[count++] = 0;
    for (int i = 0; i < count; ++i) {
        int p = params[i];
        if (p == 0) { term.fg = DEFAULT_FG; term.bg = DEFAULT_BG; term.bold = 0; term.inverse = 0; }
        else if (p == 1) term.bold = 1;
        else if (p == 22) term.bold = 0;
        else if (p == 7) term.inverse = 1;
        else if (p == 27) term.inverse = 0;
        else if (p >= 30 && p <= 37) term.fg = palette16[p - 30 + (term.bold ? 8 : 0)];
        else if (p == 39) term.fg = DEFAULT_FG;
        else if (p >= 40 && p <= 47) term.bg = palette16[p - 40];
        else if (p == 49) term.bg = DEFAULT_BG;
        else if (p >= 90 && p <= 97) term.fg = palette16[p - 90 + 8];
        else if (p >= 100 && p <= 107) term.bg = palette16[p - 100 + 8];
        else if ((p == 38 || p == 48) && i + 2 < count && params[i + 1] == 5) {
            uint32_t c = xterm_color(params[i + 2] & 255);
            if (p == 38) term.fg = c; else term.bg = c;
            i += 2;
        } else if ((p == 38 || p == 48) && i + 4 < count && params[i + 1] == 2) {
            uint32_t c = UI_RGB(params[i + 2] & 255, params[i + 3] & 255, params[i + 4] & 255);
            if (p == 38) term.fg = c; else term.bg = c;
            i += 4;
        }
    }
}

static void clear_screen(void) {
    term.head = 0;
    term.up = 0;
    term.count = 1;
    term.line_len[0] = 0;
    term.cursor_x = 0;
    term.scroll = 0;
    sel_active = 0;
}

static void csi(char final) {
    int n = atoi(term.esc_buffer);
    if (n <= 0) n = 1;
    switch (final) {
    case 'm': apply_sgr(); break;
    case 'A': term.up += n; if (term.up > term.count - 1) term.up = term.count - 1; break;
    case 'B': term.up -= n; if (term.up < 0) term.up = 0; break;
    case 'C': term.cursor_x += n; if (term.cursor_x >= cols) term.cursor_x = cols - 1; break;
    case 'D': term.cursor_x -= n; if (term.cursor_x < 0) term.cursor_x = 0; break;
    case 'G': term.cursor_x = n - 1; break;
    case 'K': {
        int mode = atoi(term.esc_buffer);
        int *length = current_length();
        if (mode == 0 && *length > term.cursor_x) *length = term.cursor_x;
        if (mode == 2) *length = 0;
        break;
    }
    case 'J': if (atoi(term.esc_buffer) == 2) clear_screen(); break;
    case 'H': if (!term.esc_length) clear_screen(); break;
    default: break;
    }
}

static void term_write_n(const char *s, size_t n) {
    const char *end = s + n;
    sel_active = 0;
    while (s < end) {
        unsigned char c = (unsigned char)*s;
        if (term.esc_state == 1) {
            s++;
            if (c == '[') { term.esc_state = 2; term.esc_length = 0; } else term.esc_state = 0;
            continue;
        }
        if (term.esc_state == 2) {
            s++;
            if ((c >= '0' && c <= '9') || c == ';' || c == '?') {
                if (term.esc_length < (int)sizeof(term.esc_buffer) - 1) term.esc_buffer[term.esc_length++] = (char)c;
                term.esc_buffer[term.esc_length] = 0;
            } else {
                term.esc_buffer[term.esc_length] = 0;
                csi((char)c);
                term.esc_state = 0;
            }
            continue;
        }
        if (c == 0x1b) { term.esc_state = 1; s++; continue; }
        if (c == '\n') { new_line(); s++; continue; }
        if (c == '\r') { term.cursor_x = 0; s++; continue; }
        if (c == '\b') { if (term.cursor_x) term.cursor_x--; s++; continue; }
        if (c == '\t') { do put_char(' '); while (term.cursor_x % 8); s++; continue; }
        if (c < 32) { s++; continue; }
        const char *p = s;
        uint32_t cp = ui_utf8_next(&p);
        s = p > end ? end : p;
        put_char(cp);
    }
    ui_app_redraw(&app);
}

static void term_write(const char *s) { term_write_n(s, strlen(s)); }

/* ---------------------------------------------------------------------------
 * Shell session
 * ------------------------------------------------------------------------- */
static struct { emuru_process proc; emuru_pipe input; int alive; uint64_t exited_us; int sent_cols, sent_rows; } shell;

static void shell_env(void) {
    char text[16];
    emuru_setenv("EMURU_TTY", "1");
    snprintf(text, sizeof(text), "%d", cols);
    emuru_setenv("COLUMNS", text);
    snprintf(text, sizeof(text), "%d", rows);
    emuru_setenv("LINES", text);
    emuru_setenv("TERM", "emuru-256color");
    emuru_setenv("COLORTERM", "truecolor");
    if (!getenv("HOME")) emuru_setenv("HOME", "/home/system");
    emuru_setenv("PWD", "/home/system");
    emuru_setenv("PATH", "/system/bin:/system/apps");
}

static int shell_start(void) {
    const emuru_environment *env = emuru_env();
    shell_env();
    emuru_pipe rd, wr;
    if (emuru_pipe_create(&rd, &wr) < 0) return -1;
    unsigned grants = EMURU_GRANT_FILES_READ | EMURU_GRANT_FILES_WRITE | EMURU_GRANT_LAUNCHER;
    if (env->gpu) grants |= EMURU_GRANT_GPU;
    if (env->input) grants |= EMURU_GRANT_INPUT;
    if (env->ark) grants |= EMURU_GRANT_ARK | EMURU_GRANT_TRACE;
    if (env->network) grants |= EMURU_GRANT_NETWORK;
    if (env->topics) grants |= EMURU_GRANT_TOPICS;
    long spawned = emuru_process_spawn("/system/bin/sh", "", grants, rd, &shell.proc);
    emuru_object_close(rd.token);            /* the shell holds its own reader now */
    if (spawned < 0) {
        emuru_object_close(wr.token);
        return -1;
    }
    shell.input = wr;
    shell.alive = 1;
    shell.sent_cols = cols;
    shell.sent_rows = rows;
    return 0;
}

static void shell_send(const char *data, size_t n) {
    if (!shell.alive) return;
    size_t done = 0;
    int spins = 0;
    while (done < n && spins < 200) {
        long w = emuru_pipe_write(shell.input, data + done, n - done);
        if (w > 0) done += (size_t)w;
        else if (w == EMURU_EAGAIN) { emuru_sleep_us(500); ++spins; }
        else break;
    }
}

/* Returns 1 when the screen changed (output arrived, a new shell started). */
static int shell_poll(void) {
    if (!shell.alive) {
        if (emuru_time_us() - shell.exited_us > 400000 && shell_start() == 0) {
            term_write("\x1b[2m[new shell]\x1b[0m\r\n");
            return 1;
        }
        return 0;
    }
    char buffer[4096];
    int changed = 0;
    for (int i = 0; i < 16; ++i) {
        long n = emuru_pipe_read(shell.proc.output, buffer, sizeof(buffer));
        if (n > 0) { term_write_n(buffer, (size_t)n); changed = 1; continue; }
        break;
    }
    static uint64_t last_check;
    uint64_t now = emuru_time_us();
    if (now - last_check < 500000) return changed;
    last_check = now;
    /* Tell the shell the grid size when the window was resized. */
    if (shell.sent_cols != cols || shell.sent_rows != rows) {
        char report[40];
        int n = snprintf(report, sizeof(report), "\x1b[8;%d;%dt", rows, cols);
        shell_send(report, (size_t)n);
        shell.sent_cols = cols;
        shell.sent_rows = rows;
    }
    emuru_process_info list[96];
    long count = emuru_system_processes(list, 96);
    int alive = 0;
    for (long i = 0; i < count; ++i) if (list[i].pid == shell.proc.pid) alive = 1;
    if (!alive) {
        long n;
        while ((n = emuru_pipe_read(shell.proc.output, buffer, sizeof(buffer))) > 0) term_write_n(buffer, (size_t)n);
        emuru_process_wait(shell.proc.pid);
        emuru_process_reap(shell.proc.pid);
        emuru_object_close(shell.proc.output.token);
        if (shell.proc.control) emuru_object_close(shell.proc.control);
        emuru_object_close(shell.input.token);
        shell.alive = 0;
        shell.exited_us = now;
        term_write("\r\n\x1b[33m[shell exited]\x1b[0m\r\n");
        return 1;
    }
    return changed;
}

/* Output is polled without drawing: 60 Hz while text is flowing, easing to
 * 20 Hz after a second of quiet. Only real output costs a frame. */
static int term_poll(ui_app *a) {
    static int quiet;
    int changed = shell_poll();
    if (changed) { quiet = 0; a->poll_interval_us = 16000; }
    else if (++quiet > 60) a->poll_interval_us = 50000;
    return changed;
}

/* ---------------------------------------------------------------------------
 * Selection, clipboard and keyboard
 * ------------------------------------------------------------------------- */

static void utf8_put(char *buf, size_t *n, size_t cap, uint32_t cp) {
    if (*n + 5 > cap) return;
    if (cp < 0x80) buf[(*n)++] = (char)cp;
    else if (cp < 0x800) { buf[(*n)++] = (char)(0xc0 | (cp >> 6)); buf[(*n)++] = (char)(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { buf[(*n)++] = (char)(0xe0 | (cp >> 12)); buf[(*n)++] = (char)(0x80 | ((cp >> 6) & 63)); buf[(*n)++] = (char)(0x80 | (cp & 63)); }
    else { buf[(*n)++] = (char)(0xf0 | (cp >> 18)); buf[(*n)++] = (char)(0x80 | ((cp >> 12) & 63)); buf[(*n)++] = (char)(0x80 | ((cp >> 6) & 63)); buf[(*n)++] = (char)(0x80 | (cp & 63)); }
}

/* Selection endpoints in (line, column) order. */
static void sel_order(int *l0, int *c0, int *l1, int *c1) {
    int swap = sel_al > sel_bl || (sel_al == sel_bl && sel_ac > sel_bc);
    *l0 = swap ? sel_bl : sel_al; *c0 = swap ? sel_bc : sel_ac;
    *l1 = swap ? sel_al : sel_bl; *c1 = swap ? sel_ac : sel_bc;
}
static int selection_nonempty(void) { return sel_active && (sel_al != sel_bl || sel_ac != sel_bc); }

static void copy_selection(void) {
    if (!selection_nonempty()) return;
    int l0, c0, l1, c1;
    sel_order(&l0, &c0, &l1, &c1);
    static char buf[65536];
    size_t n = 0;
    for (int l = l0; l <= l1 && l < term.count; ++l) {
        cell *line = term.lines[line_index(l)];
        int len = term.line_len[line_index(l)];
        int from = l == l0 ? c0 : 0, to = l == l1 ? c1 : len;
        if (to > len) to = len;
        while (to > from && (line[to - 1].ch == ' ' || !line[to - 1].ch)) to--;   /* trim trailing blanks */
        for (int c = from; c < to; ++c) utf8_put(buf, &n, sizeof(buf), line[c].ch ? line[c].ch : ' ');
        if (l < l1 && n + 1 < sizeof(buf)) buf[n++] = '\n';
    }
    ui_clipboard_put(buf, n);
}

static void paste_clipboard(void) {
    size_t n = 0;
    char *buf = ui_clipboard_get(&n);
    if (!buf) return;
    char *clean = malloc(n + 1);
    if (!clean) { free(buf); return; }
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\n' || c == '\r') { if (m && clean[m - 1] != ' ') clean[m++] = ' '; continue; }  /* a paste never submits */
        if (c >= 32 && c < 127) clean[m++] = (char)c;
        else if (c == '\t') clean[m++] = ' ';
    }
    free(buf);
    term.scroll = 0;
    shell_send(clean, m);
    free(clean);
}

static void on_key(const emuru_event *e) {
    if (e->value == 0) return;
    int ctrl = (e->modifiers & EMURU_MOD_CTRL) != 0;
    int shift = (e->modifiers & EMURU_MOD_SHIFT) != 0;
    uint32_t code = e->code;
    if ((ctrl && shift && code == 46 /* C */) || (ctrl && code == 46 && selection_nonempty())) {
        copy_selection();
        sel_active = 0;
        return;
    }
    if ((ctrl && code == 47 /* V */) || (shift && code == EMURU_KEY_INSERT)) { paste_clipboard(); return; }
    if (code == EMURU_KEY_PAGEUP) { term.scroll += rows / 2; return; }
    if (code == EMURU_KEY_PAGEDOWN) { term.scroll -= rows / 2; if (term.scroll < 0) term.scroll = 0; return; }
    const char *seq = 0;
    char one[2] = { 0, 0 };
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
    default: break;
    }
    if (!seq && ctrl) {
        uint32_t letter = emuru_key_text(code, 0);
        if (letter >= 'a' && letter <= 'z') { one[0] = (char)(letter & 0x1f); seq = one; }
    }
    if (!seq && e->text >= 32 && e->text < 127) { one[0] = (char)e->text; seq = one; }
    if (!seq) return;
    term.scroll = 0;
    shell_send(seq, strlen(seq));
}

/* ---------------------------------------------------------------------------
 * Rendering
 * ------------------------------------------------------------------------- */
#define PAD_X 10
#define PAD_Y 8

static void draw(ui_app *a, ui_gfx *g) {
    shell_poll();
    cols = (int)((a->width - PAD_X * 2) / cell_w);
    rows = (int)((a->height - PAD_Y * 2) / cell_h);
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (cols < 10) cols = 10;
    if (rows < 2) rows = 2;
    ui_fill(g, 0, 0, (float)a->width, (float)a->height, DEFAULT_BG);
    int max_scroll = term.count > rows ? term.count - rows : 0;
    if (term.scroll > max_scroll) term.scroll = max_scroll;
    int first = term.count - rows - term.scroll;
    if (first < 0) first = 0;
    for (int r = 0; r < rows && first + r < term.count; ++r) {
        int n = first + r;
        cell *line = term.lines[line_index(n)];
        int length = term.line_len[line_index(n)];
        float y = (float)(PAD_Y + r * cell_h);
        /* Backgrounds (runs) */
        int c = 0;
        while (c < length) {
            uint32_t bg = line[c].bg;
            int start = c;
            while (c < length && line[c].bg == bg) c++;
            if (bg != DEFAULT_BG) ui_fill(g, (float)(PAD_X + start * cell_w), y, (float)((c - start) * cell_w), (float)cell_h, bg);
        }
        /* Glyphs */
        for (c = 0; c < length; ++c) {
            uint32_t ch = line[c].ch;
            if (ch == ' ' || !ch) continue;
            ui_font *font = line[c].bold && mono_bold ? mono_bold : mono;
            ui_glyph_draw(g, font, ch, (float)(PAD_X + c * cell_w), y + 1, line[c].fg);
        }
    }
    /* Mouse selection (drag), copied to the shared clipboard on release. */
    {
        int row = (int)((a->mouse_y - PAD_Y) / cell_h);
        if (row < 0) row = 0;
        if (row >= rows) row = rows - 1;
        int col = (int)((a->mouse_x - PAD_X + cell_w / 2) / cell_w);
        if (col < 0) col = 0;
        if (col > cols) col = cols;
        int line = first + row;
        if (line >= term.count) line = term.count - 1;
        if (a->mouse_pressed && a->mouse_x >= 0 && a->mouse_y >= 0) {
            sel_down = 1; sel_active = 1;
            sel_al = sel_bl = line; sel_ac = sel_bc = col;
        } else if (sel_down && a->mouse_down) { sel_bl = line; sel_bc = col; }
        if (sel_down && !a->mouse_down) {
            sel_down = 0;
            if (selection_nonempty()) copy_selection(); else sel_active = 0;
        }
    }
    if (selection_nonempty()) {
        int l0, c0, l1, c1;
        sel_order(&l0, &c0, &l1, &c1);
        for (int r = 0; r < rows && first + r < term.count; ++r) {
            int n = first + r;
            if (n < l0 || n > l1) continue;
            int from = n == l0 ? c0 : 0, to = n == l1 ? c1 : term.line_len[line_index(n)];
            if (to <= from) continue;
            ui_fill(g, (float)(PAD_X + from * cell_w), (float)(PAD_Y + r * cell_h), (float)((to - from) * cell_w),
                    (float)cell_h, SELECTED);
        }
    }
    /* Cursor */
    if (!term.scroll) {
        int up = 0;
        /* After the last column the cursor waits for the wrap: show it on
         * the last cell, not outside the grid. */
        int ccol = term.cursor_x < cols ? term.cursor_x : cols - 1;
        int visible_row = term.count - 1 - up - first;
        uint64_t now = emuru_time_us();
        int on = ((now / 530000) & 1) == 0 || !a->focused;
        if (visible_row >= 0 && visible_row < rows && on) {
            float x = (float)(PAD_X + ccol * cell_w), y = (float)(PAD_Y + visible_row * cell_h);
            if (a->focused) {
                ui_fill(g, x, y + 1, (float)cell_w, (float)cell_h - 2, DEFAULT_FG);
                int li = line_index(term.count - 1 - up);
                cell *line = term.lines[li];
                if (ccol < term.line_len[li] && line[ccol].ch != ' ')
                    ui_glyph_draw(g, mono, line[ccol].ch, x, y + 1, DEFAULT_BG);
            } else {
                ui_border(g, x, y + 1, (float)cell_w, (float)cell_h - 2, 1, DEFAULT_FG);
            }
        }
    }
    /* Scrollback indicator */
    if (term.scroll) {
        char label[48];
        snprintf(label, sizeof(label), "  scrollback %d/%d  ", term.scroll, max_scroll);
        float w = ui_text_width(ui_small, label);
        ui_fill(g, a->width - w - 16, 6, w + 8, 20, DEFAULT_FG);
        ui_text(g, ui_small, a->width - w - 12, 8, DEFAULT_BG, label);
    }
    /* Output arrives through term_poll; nothing to redraw on a timer. */
    a->animating = 0;
    a->redraw_interval_us = 0;
}

static void event(ui_app *a, const emuru_event *e) {
    if (e->kind == EMURU_EVENT_KEY) on_key(e);
    else if (e->kind == EMURU_EVENT_WHEEL) {
        term.scroll += e->value * 3;
        if (term.scroll < 0) term.scroll = 0;
    }
    (void)a;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (ui_app_init(&app, "Terminal", 980, 620, 360, 200, EMURU_WINDOW_RESIZABLE)) return 1;
    ui_theme_remap(2);
    mono = ui_font_get("mono", 15);
    mono_bold = ui_font_get("mono-bold", 15);
    ui_small = ui_font_get("ui-regular", 12);
    if (mono) {
        const ui_glyph *g = ui_font_glyph(mono, 'M');
        cell_w = g ? (int)(g->advance + 0.5f) : 9;
        cell_h = mono->line_height + 2;
    }
    term.lines = calloc(SCROLLBACK, sizeof(*term.lines));
    if (!term.lines) return 1;
    const ui_theme *theme = ui_theme_get();
    palette16 = dark16;
    if (!theme->dark) { palette16 = paper16; DEFAULT_FG = theme->text; DEFAULT_BG = theme->bg; SELECTED = 0xffc3c8c2; }
    ui_theme_remap(0);
    term.fg = DEFAULT_FG;
    term.bg = DEFAULT_BG;
    clear_screen();
    cols = (int)((980 - 20) / cell_w);
    rows = (int)((620 - 16) / cell_h);
    if (shell_start() < 0) term_write("\x1b[31mterminal: cannot start /system/bin/sh\x1b[0m\r\n");
    app.draw = draw;
    app.poll = term_poll;
    app.poll_interval_us = 16000;
    app.event = event;
    ui_app_run(&app);
    if (shell.alive) emuru_process_terminate(&shell.proc);
    return 0;
}
