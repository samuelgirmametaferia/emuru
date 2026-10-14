/* Notes — a plain text editor.
 *
 * Menus (File / Edit / Format / View / Help), undo/redo, word wrap with
 * horizontal scrolling when it is off, keyboard and mouse selection, a
 * clipboard object shared by every app (/home/system/.clipboard), open and
 * save-as dialogs over ObjectFS, a status bar and zoom.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <emuru/object.h>
#include "kit.h"

#define MENU_H 32
#define STATUS_H 24
#define SCROLL_W 12
#define MARGIN 16
#define CLIPBOARD "/home/system/.clipboard"
#define DOCS "/home/system/Documents"

static ui_app app;
static char *text;
static size_t length, capacity;
static size_t caret, anchor;          /* selection is [min, max) of caret/anchor */
static float scroll_y, scroll_x;
static char path[160];
static int modified, word_wrap = 1, status_bar = 1, zoom_index = 2;
static int open_menu = -1;
static int dialog_open;               /* 0 none, 1 open, 2 save as */
static int about_open;
static int confirm_open, confirm_pending;   /* unsaved-changes prompt before New / Open */
static char dialog_path[160], dialog_name[96] = "untitled.txt", dialog_error[96];
static float preferred_x = -1;
static unsigned text_version, layout_version = (unsigned)-1;
static float layout_width = -1, layout_cw;
static int layout_wrap = -1;
static char message[96];
static uint64_t message_until, last_input_us;
static int drag_select;
static const int zoom_sizes[] = { 12, 14, 15, 16, 18, 20, 24 };
#define ZOOM_DEFAULT 2

static void say(const char *fmt, const char *arg) {
    snprintf(message, sizeof(message), fmt, arg ? arg : "");
    message_until = emuru_time_us() + 4000000;
    app.dirty = 1;
}

/* ---- buffer + undo ------------------------------------------------------- */
typedef struct { size_t pos; char *data; size_t len; int insert; unsigned group; } edit_op;
static edit_op *undo_stack, *redo_stack;
static size_t undo_n, undo_cap, redo_n, redo_cap;
static unsigned group_id = 1;
static int typing_run;                /* consecutive single-character insertions share a group */

static void reserve(size_t n) {
    if (n + 1 <= capacity) return;
    size_t c = capacity ? capacity : 4096;
    while (c < n + 1) c *= 2;
    text = realloc(text, c);
    capacity = c;
}
static size_t sel_start(void) { return caret < anchor ? caret : anchor; }
static size_t sel_end(void) { return caret < anchor ? anchor : caret; }
static int has_selection(void) { return caret != anchor; }
static int is_cont(size_t i) { return i < length && ((unsigned char)text[i] & 0xc0) == 0x80; }
static size_t prev_char(size_t i) { if (i) i--; while (i && is_cont(i)) i--; return i; }
static size_t next_char(size_t i) { if (i < length) i++; while (i < length && is_cont(i)) i++; return i; }

static void raw_delete(size_t a, size_t b) {
    memmove(text + a, text + b, length - b);
    length -= b - a;
    text[length] = 0;
    text_version++;
}
static void raw_insert(size_t at, const char *s, size_t n) {
    reserve(length + n);
    memmove(text + at + n, text + at, length - at);
    memcpy(text + at, s, n);
    length += n;
    text[length] = 0;
    text_version++;
}
static void push_op(edit_op **stack, size_t *n, size_t *cap, edit_op op) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 256; *stack = realloc(*stack, *cap * sizeof(edit_op)); }
    (*stack)[(*n)++] = op;
}
static void clear_redo(void) {
    for (size_t i = 0; i < redo_n; ++i) free(redo_stack[i].data);
    redo_n = 0;
}
static void record(size_t pos, const char *data, size_t len, int insert) {
    clear_redo();
    if (undo_n > 4000) {                       /* bound memory: drop the oldest group */
        unsigned g = undo_stack[0].group;
        size_t drop = 0;
        while (drop < undo_n && undo_stack[drop].group == g) free(undo_stack[drop++].data);
        memmove(undo_stack, undo_stack + drop, (undo_n - drop) * sizeof(edit_op));
        undo_n -= drop;
    }
    char *copy = malloc(len ? len : 1);
    memcpy(copy, data, len);
    push_op(&undo_stack, &undo_n, &undo_cap, (edit_op){ pos, copy, len, insert, group_id });
}
static void end_group(void) { group_id++; typing_run = 0; }

static void delete_range(size_t a, size_t b) {
    if (b <= a) return;
    record(a, text + a, b - a, 0);
    raw_delete(a, b);
    caret = anchor = a;
    modified = 1;
}
static void insert(const char *s, size_t n) {
    int replaced = 0;
    if (has_selection()) { end_group(); delete_range(sel_start(), sel_end()); replaced = 1; }
    if (!replaced && !(typing_run && n == 1 && s[0] != '\n')) group_id++;
    typing_run = !replaced && n == 1 && s[0] != '\n' && s[0] != ' ';
    record(caret, s, n, 1);
    raw_insert(caret, s, n);
    caret += n;
    anchor = caret;
    modified = 1;
}

static void apply_group(edit_op **from, size_t *from_n, edit_op **to, size_t *to_n, size_t *to_cap, int undoing) {
    if (!*from_n) return;
    unsigned g = (*from)[*from_n - 1].group;
    size_t where = 0;
    while (*from_n && (*from)[*from_n - 1].group == g) {
        edit_op op = (*from)[--(*from_n)];
        int remove = undoing ? op.insert : !op.insert;
        if (remove) { raw_delete(op.pos, op.pos + op.len); where = op.pos; }
        else { raw_insert(op.pos, op.data, op.len); where = op.pos + op.len; }
        push_op(to, to_n, to_cap, op);
    }
    caret = anchor = where > length ? length : where;
    modified = 1;
    typing_run = 0;
    group_id++;
}
static void undo(void) { apply_group(&undo_stack, &undo_n, &redo_stack, &redo_n, &redo_cap, 1); }
static void redo(void) {
    /* Redo replays in original order, so reverse the stored (stack) order. */
    if (!redo_n) return;
    unsigned g = redo_stack[redo_n - 1].group;
    size_t where = 0;
    while (redo_n && redo_stack[redo_n - 1].group == g) {
        edit_op op = redo_stack[--redo_n];
        if (op.insert) { raw_insert(op.pos, op.data, op.len); where = op.pos + op.len; }
        else { raw_delete(op.pos, op.pos + op.len); where = op.pos; }
        push_op(&undo_stack, &undo_n, &undo_cap, op);
    }
    caret = anchor = where > length ? length : where;
    modified = 1;
    typing_run = 0;
    group_id++;
}
static void reset_history(void) {
    for (size_t i = 0; i < undo_n; ++i) free(undo_stack[i].data);
    undo_n = 0;
    clear_redo();
    typing_run = 0;
}

/* ---- files ----------------------------------------------------------------- */
static void update_title(void) {
    static char last[128];
    char title[128];
    const char *slash = path[0] ? strrchr(path, '/') : 0;
    const char *name = path[0] ? (slash ? slash + 1 : path) : "Untitled";
    snprintf(title, sizeof(title), "%s%s - Notes", modified ? "*" : "", name);
    if (strcmp(title, last)) {
        emuru_strlcpy(last, title, sizeof(last));
        emuru_window_set_title(app.window, title);
    }
}

static int load(const char *p) {
    emuru_file file;
    if (emuru_namespace_is_directory(emuru_root_namespace(), p) == 1) return -1;
    if (emuru_namespace_open(emuru_root_namespace(), p, EMURU_OPEN_READ, &file) < 0) return -1;
    size_t n_total = 0;
    reserve(65536);
    for (;;) {
        reserve(n_total + 65536);
        long n = emuru_file_read(file, n_total, text + n_total, 65536);
        if (n <= 0) break;
        n_total += (size_t)n;
        if (n < 65536) break;
    }
    emuru_object_close(file.token);
    length = n_total;
    text[length] = 0;
    text_version++;
    caret = anchor = 0;
    scroll_y = scroll_x = 0;
    modified = 0;
    reset_history();
    emuru_strlcpy(path, p, sizeof(path));
    update_title();
    return 0;
}

static int save_as(const char *p) {
    char dir[160];
    emuru_strlcpy(dir, p, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) { *slash = 0; emuru_namespace_create_directory(emuru_root_namespace(), dir); }
    emuru_file file;
    if (emuru_namespace_open(emuru_root_namespace(), p, EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &file) < 0)
        return -1;
    long n = length ? emuru_file_write(file, 0, text, length) : 0;
    emuru_object_close(file.token);
    if (n != (long)length) return -1;
    emuru_strlcpy(path, p, sizeof(path));
    modified = 0;
    update_title();
    return 0;
}

static void open_dialog(int mode) {
    dialog_open = mode;
    dialog_error[0] = 0;
    char start[160];
    emuru_strlcpy(start, path[0] ? path : DOCS "/", sizeof(start));
    if (mode == 1) {
        char *slash = strrchr(start, '/');
        if (slash) slash[1] = 0;
        emuru_strlcpy(dialog_path, start, sizeof(dialog_path));
    } else {
        const char *slash = path[0] ? strrchr(path, '/') : 0;
        emuru_strlcpy(dialog_name, slash ? slash + 1 : "untitled.txt", sizeof(dialog_name));
        if (path[0]) emuru_strlcpy(dialog_path, path, sizeof(dialog_path));
        else snprintf(dialog_path, sizeof(dialog_path), DOCS "/%s", dialog_name);
    }
}

static void save(void) {
    if (!path[0]) { open_dialog(2); return; }
    if (save_as(path)) say("Could not save %s", path);
    else say("Saved %s", path);
}

/* Window close: never lose work. A document with a name is saved in place; an
 * untitled one with content is kept in Documents. */
static void autosave_on_exit(void) {
    if (!modified) return;
    if (path[0]) { save_as(path); return; }
    if (!length) return;
    char p[96];
    for (int n = 0; n < 100; ++n) {
        if (n) snprintf(p, sizeof(p), DOCS "/untitled-%d.txt", n); else snprintf(p, sizeof(p), DOCS "/untitled.txt");
        emuru_entry e;
        if (emuru_namespace_describe(emuru_root_namespace(), p, &e) != EMURU_OK) break;
    }
    save_as(p);
}

static void copy_selection(void) {
    if (!has_selection()) return;
    emuru_file file;
    if (emuru_namespace_open(emuru_root_namespace(), CLIPBOARD,
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &file) < 0) return;
    emuru_file_write(file, 0, text + sel_start(), sel_end() - sel_start());
    emuru_object_close(file.token);
}
static void paste(void) {
    emuru_file file;
    if (emuru_namespace_open(emuru_root_namespace(), CLIPBOARD, EMURU_OPEN_READ, &file) < 0) return;
    static char buffer[65536];
    long n = emuru_file_read(file, 0, buffer, sizeof(buffer));
    emuru_object_close(file.token);
    if (n > 0) { end_group(); insert(buffer, (size_t)n); end_group(); }
}

/* ---- layout ------------------------------------------------------------------ */
typedef struct { size_t start, end; } visual_line;
static visual_line *lines;
static size_t line_count, line_capacity;
static ui_font *body;
static float cw = 8, tab_w = 32;
static int line_h = 20;

/* Advance of the byte at i when the pen is at x (monospace cell grid). */
static float step(size_t i, float x) {
    unsigned char c = (unsigned char)text[i];
    if (c == '\t') return tab_w - fmodf(x, tab_w);
    if (c == '\r' || (c & 0xc0) == 0x80) return 0;
    return cw;
}

static void layout(float width) {
    if (layout_version == text_version && layout_width == width && layout_cw == cw && layout_wrap == word_wrap && line_count)
        return;
    layout_version = text_version; layout_width = width; layout_cw = cw; layout_wrap = word_wrap;
    line_count = 0;
    size_t i = 0;
    for (;;) {
        size_t start = i;
        float x = 0;
        size_t last_space = (size_t)-1;
        while (i < length && text[i] != '\n') {
            float a = step(i, x);
            if (word_wrap && x + a > width && i > start) {
                if (last_space != (size_t)-1 && last_space > start) i = last_space + 1;
                break;
            }
            if (text[i] == ' ') last_space = i;
            x += a;
            i++;
        }
        while (i < length && is_cont(i)) i++;
        if (line_count == line_capacity) {
            line_capacity = line_capacity ? line_capacity * 2 : 1024;
            lines = realloc(lines, line_capacity * sizeof(*lines));
        }
        lines[line_count++] = (visual_line){ start, i };
        if (i < length && text[i] == '\n') {
            i++;
            if (i == length) { lines[line_count++] = (visual_line){ i, i }; break; }
            continue;
        }
        if (i >= length) break;
    }
    if (!line_count) { lines[0] = (visual_line){ 0, 0 }; line_count = 1; }
}

static size_t line_of(size_t offset) {
    size_t lo = 0, hi = line_count;           /* last line whose start <= offset */
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (lines[mid].start <= offset) lo = mid; else hi = mid;
    }
    /* A wrapped line break belongs to the line that follows (caret at start). */
    return lo;
}

static float x_in_line(size_t l, size_t offset) {
    float x = 0;
    for (size_t i = lines[l].start; i < offset && i < lines[l].end; ++i) x += step(i, x);
    return x;
}
static float x_of(size_t offset) { return x_in_line(line_of(offset), offset); }

static size_t offset_at(size_t l, float x) {
    if (l >= line_count) l = line_count - 1;
    float px = 0;
    size_t i = lines[l].start;
    while (i < lines[l].end) {
        float a = step(i, px);
        if (px + a * 0.5f > x) break;
        px += a;
        i = next_char(i);
    }
    return i > lines[l].end ? lines[l].end : i;
}

/* ---- menus ------------------------------------------------------------------ */
typedef struct { const char *label, *shortcut; int action; } menu_item;
enum { A_NONE, A_NEW, A_OPEN, A_SAVE, A_SAVE_AS, A_EXIT, A_UNDO, A_REDO, A_CUT, A_COPY, A_PASTE, A_DELETE,
       A_SELECT_ALL, A_WRAP, A_ZOOM_IN, A_ZOOM_OUT, A_ZOOM_RESET, A_STATUS, A_ABOUT, A_TIME };
static const menu_item file_menu[] = { { "New", "Ctrl+N", A_NEW }, { "Open...", "Ctrl+O", A_OPEN },
    { "Save", "Ctrl+S", A_SAVE }, { "Save As...", "Ctrl+Shift+S", A_SAVE_AS }, { 0, 0, 0 }, { "Exit", "", A_EXIT } };
static const menu_item edit_menu[] = { { "Undo", "Ctrl+Z", A_UNDO }, { "Redo", "Ctrl+Y", A_REDO }, { 0, 0, 0 },
    { "Cut", "Ctrl+X", A_CUT }, { "Copy", "Ctrl+C", A_COPY }, { "Paste", "Ctrl+V", A_PASTE },
    { "Delete", "Del", A_DELETE }, { 0, 0, 0 }, { "Select All", "Ctrl+A", A_SELECT_ALL }, { "Time/Date", "F5", A_TIME } };
static const menu_item format_menu[] = { { "Word Wrap", "", A_WRAP } };
static const menu_item view_menu[] = { { "Zoom In", "Ctrl+Plus", A_ZOOM_IN }, { "Zoom Out", "Ctrl+Minus", A_ZOOM_OUT },
    { "Reset Zoom", "Ctrl+0", A_ZOOM_RESET }, { "Status Bar", "", A_STATUS } };
static const menu_item help_menu[] = { { "About Notes", "", A_ABOUT } };
static const struct { const char *title; const menu_item *items; int count; } menus[] = {
    { "File", file_menu, 6 }, { "Edit", edit_menu, 10 }, { "Format", format_menu, 1 },
    { "View", view_menu, 4 }, { "Help", help_menu, 1 },
};

static int item_enabled(int a) {
    switch (a) {
    case A_UNDO: return undo_n > 0;
    case A_REDO: return redo_n > 0;
    case A_CUT: case A_COPY: case A_DELETE: return has_selection();
    case A_ZOOM_IN: return zoom_index < 6;
    case A_ZOOM_OUT: return zoom_index > 0;
    case A_ZOOM_RESET: return zoom_index != ZOOM_DEFAULT;
    default: return 1;
    }
}

static void do_new(void) {
    length = 0; text[0] = 0; text_version++;
    caret = anchor = 0; scroll_y = scroll_x = 0;
    path[0] = 0; modified = 0;
    reset_history();
    update_title();
}

static void action(int a);
/* Run `a` now, or ask first when there are unsaved changes. */
static void guarded(int a) {
    if (modified && length) { confirm_open = 1; confirm_pending = a; return; }
    if (a == A_NEW) do_new();
    else if (a == A_OPEN) open_dialog(1);
}

static void action(int a) {
    end_group();
    switch (a) {
    case A_NEW: case A_OPEN: guarded(a); break;
    case A_SAVE: save(); break;
    case A_SAVE_AS: open_dialog(2); break;
    case A_EXIT: autosave_on_exit(); app.running = 0; break;
    case A_UNDO: undo(); break;
    case A_REDO: redo(); break;
    case A_CUT: copy_selection(); delete_range(sel_start(), sel_end()); break;
    case A_COPY: copy_selection(); break;
    case A_PASTE: paste(); break;
    case A_DELETE: delete_range(sel_start(), sel_end()); break;
    case A_SELECT_ALL: anchor = 0; caret = length; break;
    case A_WRAP: word_wrap = !word_wrap; scroll_x = 0; break;
    case A_ZOOM_IN: if (zoom_index < 6) zoom_index++; break;
    case A_ZOOM_OUT: if (zoom_index > 0) zoom_index--; break;
    case A_ZOOM_RESET: zoom_index = ZOOM_DEFAULT; break;
    case A_STATUS: status_bar = !status_bar; break;
    case A_ABOUT: about_open = 1; break;
    case A_TIME: {
        time_t t = time(0);
        char stamp[64];
        strftime(stamp, sizeof(stamp), "%I:%M %p %m/%d/%Y", gmtime(&t));
        insert(stamp, strlen(stamp));
        end_group();
        break;
    }
    }
    update_title();
}

/* ---- events --------------------------------------------------------------- */
static void move_caret(size_t to, int extend) {
    caret = to;
    if (!extend) anchor = caret;
}

static void finish_dialog_load(void) {
    if (load(dialog_path)) { snprintf(dialog_error, sizeof(dialog_error), "Cannot open that file"); return; }
    dialog_open = 0;
}
static void finish_dialog_save(void) {
    size_t n = strlen(dialog_path);
    if (!n || dialog_path[n - 1] == '/') { snprintf(dialog_error, sizeof(dialog_error), "Enter a file name"); return; }
    if (save_as(dialog_path)) { snprintf(dialog_error, sizeof(dialog_error), "Cannot write there"); return; }
    dialog_open = 0;
    say("Saved %s", path);
}
static void confirm_choice(int choice) {      /* 0 save, 1 discard, 2 cancel */
    int a = confirm_pending;
    confirm_open = 0;
    if (choice == 2) return;
    if (choice == 0) {
        if (!path[0]) { open_dialog(2); return; }
        save_as(path);
    }
    modified = 0;
    if (a == A_NEW) do_new();
    else if (a == A_OPEN) open_dialog(1);
}

static void on_key(const emuru_event *e) {
    if (e->value == 0) return;
    last_input_us = emuru_time_us();
    int ctrl = (e->modifiers & EMURU_MOD_CTRL) != 0, shift = (e->modifiers & EMURU_MOD_SHIFT) != 0;
    int alt = (e->modifiers & (EMURU_MOD_ALT | EMURU_MOD_META)) != 0;
    if (dialog_open) {
        if (e->code == EMURU_KEY_ESC) dialog_open = 0;
        else if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) {
            if (dialog_open == 1) finish_dialog_load(); else finish_dialog_save();
        }
        return;               /* typing goes to the path field */
    }
    if (confirm_open) {
        if (e->code == EMURU_KEY_ESC) confirm_choice(2);
        else if (e->code == EMURU_KEY_ENTER) confirm_choice(0);
        return;
    }
    if (about_open) { if (e->code == EMURU_KEY_ESC || e->code == EMURU_KEY_ENTER) about_open = 0; return; }
    if (open_menu >= 0) {
        if (e->code == EMURU_KEY_ESC) open_menu = -1;
        else if (e->code == EMURU_KEY_LEFT) open_menu = (open_menu + 4) % 5;
        else if (e->code == EMURU_KEY_RIGHT) open_menu = (open_menu + 1) % 5;
        return;
    }
    if (ctrl) {
        switch (e->code) {
        case 49: action(A_NEW); return;          /* N */
        case 24: action(A_OPEN); return;         /* O */
        case 31: action(shift ? A_SAVE_AS : A_SAVE); return;   /* S */
        case 30: action(A_SELECT_ALL); return;   /* A */
        case 46: action(A_COPY); return;         /* C */
        case 45: action(A_CUT); return;          /* X */
        case 47: action(A_PASTE); return;        /* V */
        case 44: action(shift ? A_REDO : A_UNDO); return;      /* Z */
        case 21: action(A_REDO); return;         /* Y */
        case 13: action(A_ZOOM_IN); return;      /* = */
        case 12: action(A_ZOOM_OUT); return;     /* - */
        case 11: action(A_ZOOM_RESET); return;   /* 0 */
        case EMURU_KEY_HOME: end_group(); move_caret(0, shift); return;
        case EMURU_KEY_END: end_group(); move_caret(length, shift); return;
        }
        return;
    }
    size_t l = line_of(caret);
    switch (e->code) {
    case EMURU_KEY_LEFT:
        end_group();
        if (has_selection() && !shift) move_caret(sel_start(), 0); else if (caret) move_caret(prev_char(caret), shift);
        preferred_x = -1; return;
    case EMURU_KEY_RIGHT:
        end_group();
        if (has_selection() && !shift) move_caret(sel_end(), 0); else if (caret < length) move_caret(next_char(caret), shift);
        preferred_x = -1; return;
    case EMURU_KEY_UP:
    case EMURU_KEY_DOWN: {
        end_group();
        if (preferred_x < 0) preferred_x = x_of(caret);
        if (e->code == EMURU_KEY_UP) {
            if (l > 0) move_caret(offset_at(l - 1, preferred_x), shift); else move_caret(0, shift);
        } else {
            if (l + 1 < line_count) move_caret(offset_at(l + 1, preferred_x), shift); else move_caret(length, shift);
        }
        return;
    }
    case EMURU_KEY_HOME: end_group(); move_caret(lines[l].start, shift); preferred_x = -1; return;
    case EMURU_KEY_END: end_group(); move_caret(lines[l].end, shift); preferred_x = -1; return;
    case EMURU_KEY_PAGEUP: case EMURU_KEY_PAGEDOWN: {
        end_group();
        int rows = (int)((app.height - MENU_H - (status_bar ? STATUS_H : 0)) / line_h) - 1;
        if (rows < 1) rows = 1;
        if (preferred_x < 0) preferred_x = x_of(caret);
        long target = (long)l + (e->code == EMURU_KEY_PAGEUP ? -rows : rows);
        if (target < 0) target = 0;
        if (target >= (long)line_count) target = (long)line_count - 1;
        move_caret(offset_at((size_t)target, preferred_x), shift);
        return;
    }
    case EMURU_KEY_BACKSPACE:
        if (has_selection()) { end_group(); delete_range(sel_start(), sel_end()); }
        else if (caret) { end_group(); delete_range(prev_char(caret), caret); }
        break;
    case EMURU_KEY_DELETE:
        if (has_selection()) { end_group(); delete_range(sel_start(), sel_end()); }
        else if (caret < length) { end_group(); delete_range(caret, next_char(caret)); }
        break;
    case EMURU_KEY_ENTER: case EMURU_KEY_KPENTER: insert("\n", 1); break;
    case EMURU_KEY_TAB: insert("\t", 1); break;
    case EMURU_KEY_F5: action(A_TIME); break;
    case EMURU_KEY_ESC: end_group(); anchor = caret; return;
    default:
        if (!alt && e->text >= 32 && e->text < 127) { char c = (char)e->text; insert(&c, 1); }
        else return;
    }
    preferred_x = -1;
    update_title();
}

static void event(ui_app *a, const emuru_event *e) {
    if (e->kind == EMURU_EVENT_KEY) on_key(e);
    else if (e->kind == EMURU_EVENT_WHEEL) {
        if (dialog_open || confirm_open || about_open) return;
        if (a->modifiers & EMURU_MOD_CTRL) {
            if (e->value > 0 && zoom_index < 6) zoom_index++;
            else if (e->value < 0 && zoom_index > 0) zoom_index--;
        } else if ((a->modifiers & EMURU_MOD_SHIFT) && !word_wrap) scroll_x -= e->value * 60;
        else scroll_y -= e->value * line_h * 3;
    } else if (e->kind == EMURU_EVENT_CLOSE) autosave_on_exit();
}

/* ---- drawing -------------------------------------------------------------- */
static float menu_x(int m) {
    float x = 8;
    for (int i = 0; i < m; ++i) x += ui_text_width(K.body, menus[i].title) + 24;
    return x;
}

static void draw_menu_bar(ui_gfx *g) {
    ui_fill(g, 0, 0, app.width, MENU_H, K.panel);
    ui_fill(g, 0, MENU_H - 1, app.width, 1, K.border);
    for (int m = 0; m < 5; ++m) {
        float w = ui_text_width(K.body, menus[m].title) + 24;
        ui_rect r = { menu_x(m), 0, w, MENU_H - 1 };
        if (r.x + r.w > app.width) break;
        int over = ui_inside(&app, r);
        if (open_menu == m) ui_fill(g, r.x, r.y, r.w, r.h, K.sel);
        else if (over) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
        if (over && app.mouse_pressed) { open_menu = open_menu == m ? -1 : m; app.mouse_pressed = 0; }
        else if (over && open_menu >= 0 && open_menu != m) open_menu = m;
        ui_text_box(g, K.body, r, 1, K.text, menus[m].title);
    }
}

static void draw_menu_popup(ui_gfx *g) {
    if (open_menu < 0) return;
    const menu_item *items = menus[open_menu].items;
    int count = menus[open_menu].count;
    float label_w = 0, short_w = 0;
    for (int i = 0; i < count; ++i) {
        if (!items[i].label) continue;
        label_w = kit_maxf(label_w, ui_text_width(K.body, items[i].label));
        short_w = kit_maxf(short_w, ui_text_width(K.small, items[i].shortcut));
    }
    float w = 32 + label_w + (short_w ? 32 + short_w : 0) + 16;
    if (w < 176) w = 176;
    float x = menu_x(open_menu);
    if (x + w > app.width) x = kit_maxf(0, app.width - w);
    float item_h = 28, h = 8;
    for (int i = 0; i < count; ++i) h += items[i].label ? item_h : 9;
    ui_shadow(g, x + 2, MENU_H + 2, w, h, 0, 8, 0x50000000);
    ui_fill(g, x, MENU_H - 1, w, h + 1, K.surface);
    ui_border(g, x, MENU_H - 1, w, h + 1, 1, K.border);
    float y = MENU_H + 3;
    for (int i = 0; i < count; ++i) {
        const menu_item *item = &items[i];
        if (!item->label) { ui_fill(g, x + 8, y + 4, w - 16, 1, K.border); y += 9; continue; }
        ui_rect r = { x + 2, y, w - 4, item_h };
        int enabled = item_enabled(item->action);
        int over = ui_inside(&app, r) && enabled;
        if (over) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
        int checked = (item->action == A_WRAP && word_wrap) || (item->action == A_STATUS && status_bar);
        uint32_t col = enabled ? K.text : K.faint;
        if (checked) ui_icon(g, K.icons, ICON_CHECK, (ui_rect){ x + 8, y, 20, item_h }, K.accent);
        ui_text_box(g, K.body, (ui_rect){ x + 32, y, label_w + 8, item_h }, 0, col, item->label);
        if (item->shortcut[0])
            ui_text_box(g, K.small, (ui_rect){ x + w - 16 - short_w - 8, y, short_w + 8, item_h }, 2, enabled ? K.dim : K.faint, item->shortcut);
        if (over && app.mouse_released) { open_menu = -1; action(item->action); return; }
        y += item_h;
    }
    if (app.mouse_pressed && !(app.mouse_x >= x && app.mouse_x < x + w && app.mouse_y >= MENU_H && app.mouse_y < MENU_H + h) &&
        app.mouse_y > MENU_H) open_menu = -1;
}

typedef struct { char name[64]; int dir; unsigned long long size; } dentry;
static dentry dlg_entries[256];
static int dlg_count;
static char dlg_listed[160];
static float dlg_scroll;

static int dentry_cmp(const void *a, const void *b) {
    const dentry *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return emuru_strcasecmp(x->name, y->name);
}

static void dialog_directory(char *out, size_t n) {
    emuru_strlcpy(out, dialog_path, n);
    size_t len = strlen(out);
    if (len > 1 && out[len - 1] == '/') { out[len - 1] = 0; return; }
    char *slash = strrchr(out, '/');
    if (slash) { if (slash == out) slash[1] = 0; else *slash = 0; }
}

static void dialog_navigate(const char *dir, const char *name, int is_dir) {
    char target[160];
    snprintf(target, sizeof(target), "%s%s%s", strcmp(dir, "/") ? dir : "", "/", name);
    if (is_dir) {
        if (dialog_open == 2) snprintf(dialog_path, sizeof(dialog_path), "%s/%s", target, dialog_name);
        else snprintf(dialog_path, sizeof(dialog_path), "%s/", target);
    } else {
        emuru_strlcpy(dialog_path, target, sizeof(dialog_path));
        if (dialog_open == 2) emuru_strlcpy(dialog_name, name, sizeof(dialog_name));
    }
    dialog_error[0] = 0;
}

static void draw_dialog(ui_gfx *g) {
    if (about_open) {
        ui_rect m = kit_modal(&app, g, 400, 208);
        ui_text(g, K.title, m.x + KIT_PAD, m.y + KIT_PAD, K.text, "Notes");
        ui_text(g, K.body, m.x + KIT_PAD, m.y + 64, K.text, "Emuru plain text editor");
        ui_text(g, K.small, m.x + KIT_PAD, m.y + 88, K.dim, "Files are ObjectFS objects opened through");
        ui_text(g, K.small, m.x + KIT_PAD, m.y + 106, K.dim, "capabilities. Rendered on the GPU by Rayleigh.");
        if (kit_button(&app, g, 900, (ui_rect){ m.x + m.w - KIT_PAD - 96, m.y + m.h - KIT_PAD - KIT_ROW, 96, KIT_ROW }, "OK", KIT_PRIMARY))
            about_open = 0;
        return;
    }
    if (confirm_open) {
        ui_rect m = kit_modal(&app, g, 440, 160);
        char q[160];
        const char *slash = path[0] ? strrchr(path, '/') : 0;
        snprintf(q, sizeof(q), "Save changes to %s?", path[0] ? (slash ? slash + 1 : path) : "Untitled");
        kit_label(g, K.bold, (ui_rect){ m.x + KIT_PAD, m.y + KIT_PAD, m.w - 2 * KIT_PAD, 24 }, 0, K.text, q);
        ui_text(g, K.small, m.x + KIT_PAD, m.y + 52, K.dim, "Your changes will be lost if you do not save them.");
        float by = m.y + m.h - KIT_PAD - KIT_ROW, bx = m.x + m.w - KIT_PAD;
        if (kit_button(&app, g, 910, (ui_rect){ bx - 88, by, 88, KIT_ROW }, "Cancel", KIT_BUTTON)) confirm_choice(2);
        if (kit_button(&app, g, 911, (ui_rect){ bx - 88 - 8 - 112, by, 112, KIT_ROW }, "Don't save", KIT_BUTTON)) confirm_choice(1);
        if (kit_button(&app, g, 912, (ui_rect){ bx - 88 - 8 - 112 - 8 - 88, by, 88, KIT_ROW }, "Save", KIT_PRIMARY)) confirm_choice(0);
        return;
    }
    if (!dialog_open) return;
    ui_rect m = kit_modal(&app, g, 560, 400);
    char directory[160];
    dialog_directory(directory, sizeof(directory));
    kit_label(g, K.bold, (ui_rect){ m.x + KIT_PAD, m.y + KIT_PAD, 160, 24 }, 0, K.text, dialog_open == 1 ? "Open file" : "Save file as");
    kit_label(g, K.small, (ui_rect){ m.x + KIT_PAD + 120, m.y + KIT_PAD, m.w - 2 * KIT_PAD - 120, 24 }, 2, K.dim, directory);
    /* Directory listing, cached per directory. */
    if (strcmp(dlg_listed, directory)) {
        static emuru_entry raw[256];
        long n = emuru_namespace_list(emuru_root_namespace(), directory, raw, 256);
        dlg_count = 0;
        for (long i = 0; i < n && dlg_count < 256; ++i) {
            if (raw[i].name[0] == '.') continue;
            dentry *d = &dlg_entries[dlg_count++];
            emuru_strlcpy(d->name, raw[i].name, sizeof(d->name));
            d->dir = raw[i].kind == EMURU_ENTRY_DIRECTORY;
            d->size = raw[i].size;
        }
        qsort(dlg_entries, (size_t)dlg_count, sizeof(dentry), dentry_cmp);
        emuru_strlcpy(dlg_listed, directory, sizeof(dlg_listed));
        dlg_scroll = 0;
    }
    int up_row = strcmp(directory, "/") != 0;
    int total = dlg_count + up_row;
    float ly = m.y + 48, lh = m.h - 48 - KIT_PAD - KIT_ROW - KIT_GAP - KIT_ROW - KIT_PAD - 20;
    if (lh < 56) lh = 56;
    float row_h = 28;
    ui_fill(g, m.x + KIT_PAD, ly, m.w - 2 * KIT_PAD, lh, K.bg);
    ui_border(g, m.x + KIT_PAD, ly, m.w - 2 * KIT_PAD, lh, 1, K.border);
    float content = total * row_h, view = lh - 2;
    if (app.wheel) dlg_scroll -= app.wheel * row_h * 2;
    dlg_scroll = kit_clampf(dlg_scroll, 0, kit_maxf(0, content - view));
    ui_clip_push(g, m.x + KIT_PAD + 1, ly + 1, m.w - 2 * KIT_PAD - 2 - SCROLL_W, view);
    for (int i = 0; i < total; ++i) {
        ui_rect r = { m.x + KIT_PAD + 1, ly + 1 + i * row_h - dlg_scroll, m.w - 2 * KIT_PAD - 2 - SCROLL_W, row_h };
        if (r.y + r.h < ly || r.y > ly + lh) continue;
        int is_up = up_row && i == 0;
        const dentry *d = is_up ? 0 : &dlg_entries[i - up_row];
        char full[160];
        if (d) snprintf(full, sizeof(full), "%s%s%s", strcmp(directory, "/") ? directory : "", "/", d->name);
        int selected = d && !strcmp(full, dialog_path);
        int over = ui_inside(&app, r) && app.mouse_y > ly && app.mouse_y < ly + lh;
        kit_row_bg(g, r, selected, over, 0);
        int dir = is_up || d->dir;
        ui_icon(g, K.icons, dir ? ICON_FOLDER : ICON_DOCUMENT, (ui_rect){ r.x + 8, r.y, 24, row_h }, dir ? K.warn : K.dim);
        kit_label(g, K.body, (ui_rect){ r.x + 40, r.y, r.w - 40 - 96, row_h }, 0, K.text, is_up ? ".." : d->name);
        if (d && !d->dir) {
            char sz[24];
            kit_human_size(d->size, sz, sizeof(sz));
            ui_text_box(g, K.small, (ui_rect){ r.x + r.w - 96, r.y, 88, row_h }, 2, K.dim, sz);
        }
        if (over && app.mouse_pressed) {
            if (is_up) {
                char parent[160];
                emuru_strlcpy(parent, directory, sizeof(parent));
                char *s = strrchr(parent, '/');
                if (s) { if (s == parent) s[1] = 0; else *s = 0; }
                if (dialog_open == 2) snprintf(dialog_path, sizeof(dialog_path), "%s%s%s", parent, strcmp(parent, "/") ? "/" : "", dialog_name);
                else snprintf(dialog_path, sizeof(dialog_path), "%s%s", parent, strcmp(parent, "/") ? "/" : "");
            } else if (d->dir) {
                dialog_navigate(directory, d->name, 1);
            } else {
                int again = selected && app.double_click;
                dialog_navigate(directory, d->name, 0);
                if (app.double_click || again) { if (dialog_open == 1) finish_dialog_load(); else finish_dialog_save(); }
            }
            dialog_error[0] = 0;
        }
    }
    if (!total) ui_text_box(g, K.body, (ui_rect){ m.x + KIT_PAD, ly, m.w - 2 * KIT_PAD, lh }, 1, K.dim, "This folder is empty");
    ui_clip_pop(g);
    kit_scrollbar(&app, g, 905, (ui_rect){ m.x + m.w - KIT_PAD - 1 - SCROLL_W, ly + 1, SCROLL_W, view }, &dlg_scroll, content, view);
    /* Path field + buttons */
    float fy = ly + lh + 8;
    int r = kit_field(&app, g, 901, (ui_rect){ m.x + KIT_PAD, fy, m.w - 2 * KIT_PAD, KIT_ROW }, dialog_path, sizeof(dialog_path), "Path", 1);
    (void)r;
    if (dialog_error[0]) ui_text_box(g, K.small, (ui_rect){ m.x + KIT_PAD, fy + KIT_ROW, m.w - 2 * KIT_PAD, 20 }, 0, K.danger, dialog_error);
    float by = m.y + m.h - KIT_PAD - KIT_ROW, bx = m.x + m.w - KIT_PAD;
    if (kit_button(&app, g, 903, (ui_rect){ bx - 96, by, 96, KIT_ROW }, "Cancel", KIT_BUTTON)) dialog_open = 0;
    if (kit_button(&app, g, 902, (ui_rect){ bx - 96 - 8 - 96, by, 96, KIT_ROW }, dialog_open == 1 ? "Open" : "Save", KIT_PRIMARY)) {
        if (dialog_open == 1) finish_dialog_load(); else finish_dialog_save();
    }
}

static void draw_status(ui_gfx *g, float bottom, size_t ln, size_t col) {
    float w = (float)app.width;
    ui_fill(g, 0, bottom, w, STATUS_H, K.panel);
    ui_fill(g, 0, bottom, w, 1, K.border);
    char cell[4][40];
    snprintf(cell[0], sizeof(cell[0]), "Ln %lu, Col %lu", (unsigned long)ln, (unsigned long)col);
    snprintf(cell[1], sizeof(cell[1]), "%d%%", zoom_sizes[zoom_index] * 100 / 15);
    snprintf(cell[2], sizeof(cell[2]), "LF");
    snprintf(cell[3], sizeof(cell[3]), "UTF-8");
    /* Right-aligned fields, dropped from the far end when the bar is narrow. */
    float x = w - 8;
    int shown = 4;
    float need = 0;
    for (int i = 0; i < 4; ++i) need += ui_text_width(K.small, cell[i]) + 20;
    while (shown > 1 && w - need < 160) { shown--; need -= ui_text_width(K.small, cell[shown]) + 20; }
    for (int i = shown - 1; i >= 0; --i) {
        float fw = ui_text_width(K.small, cell[i]);
        ui_text_box(g, K.small, (ui_rect){ x - fw, bottom, fw, STATUS_H }, 0, K.dim, cell[i]);
        x -= fw + 10;
        if (i) { ui_fill(g, x, bottom + 6, 1, STATUS_H - 12, K.border); x -= 10; }
    }
    /* Left: transient message, else file + dirty marker. */
    char left[200];
    uint64_t now = emuru_time_us();
    int alert = now < message_until && message[0];
    if (alert) snprintf(left, sizeof(left), "%s", message);
    else if (path[0]) snprintf(left, sizeof(left), "%s%s", path, modified ? "  \xe2\x80\xa2 modified" : "");
    else snprintf(left, sizeof(left), "%s", modified ? "Untitled  \xe2\x80\xa2 modified" : "Untitled");
    kit_label(g, K.small, (ui_rect){ 12, bottom, x - 24, STATUS_H }, 0, alert ? K.text : K.dim, left);
}

static void draw(ui_app *a, ui_gfx *g) {
    int modal = dialog_open || about_open || confirm_open;
    kit_input saved = {0};
    uint64_t now = emuru_time_us();
    body = ui_font_get("mono", zoom_sizes[zoom_index]);
    {
        const ui_glyph *m = ui_font_glyph(body, 'M');
        cw = m ? m->advance : 8;
        tab_w = cw * 4;
        line_h = body->line_height + 4;
    }
    float top = MENU_H, bottom = a->height - (status_bar ? STATUS_H : 0);
    float view_h = bottom - top;
    int need_bar;
    float text_x = MARGIN, text_w;
    /* First pass decides whether the vertical scrollbar is needed. */
    text_w = a->width - MARGIN - SCROLL_W - 8;
    if (text_w < cw * 4) text_w = cw * 4;
    layout(word_wrap ? text_w : 1e9f);
    float content = line_count * (float)line_h + 16;
    need_bar = content > view_h;
    if (!need_bar) { text_w = a->width - 2 * MARGIN; layout(word_wrap ? text_w : 1e9f); content = line_count * (float)line_h + 16; }
    float view_w = a->width - (need_bar ? SCROLL_W : 0);
    if (modal) saved = kit_input_block(a);
    /* Mouse selection in the text area. */
    int in_text = open_menu < 0 && a->mouse_y > top && a->mouse_y < bottom && a->mouse_x < view_w;
    a->animating = 0;
    if (!modal && open_menu < 0 && (a->mouse_pressed || (drag_select && a->mouse_down))) {
        if (a->mouse_pressed && in_text) { drag_select = 1; a->keyboard_focus = 0; }
        if (drag_select) {
            float my = kit_clampf((float)a->mouse_y, top, bottom - 1);
            size_t l = (size_t)kit_maxf(0, (my - top - 8 + scroll_y) / line_h);
            if (l >= line_count) l = line_count - 1;
            size_t at = offset_at(l, (float)a->mouse_x - text_x + scroll_x);
            if (a->mouse_pressed) {
                if (a->double_click) {
                    size_t s = at, e2 = at;
                    while (s > 0 && (isalnum((unsigned char)text[s - 1]) || text[s - 1] == '_')) s--;
                    while (e2 < length && (isalnum((unsigned char)text[e2]) || text[e2] == '_')) e2++;
                    anchor = s; caret = e2;
                } else move_caret(at, (a->modifiers & EMURU_MOD_SHIFT) != 0);
                end_group();
                last_input_us = now;
            } else {
                caret = at;
                if (a->mouse_y < top) scroll_y -= 12; else if (a->mouse_y >= bottom) scroll_y += 12;   /* autoscroll */
                a->animating = 1;
            }
            preferred_x = -1;
        }
    }
    if (!a->mouse_down) drag_select = 0;
    /* Keep the caret visible after it moves. */
    static size_t last_caret = (size_t)-1;
    static unsigned last_version = (unsigned)-1;
    size_t cl = line_of(caret);
    float caret_y = cl * (float)line_h + 8;
    if (caret != last_caret || last_version != text_version) {
        if (caret_y < scroll_y + 4) scroll_y = caret_y - 4;
        if (caret_y + line_h > scroll_y + view_h - 4) scroll_y = caret_y + line_h - view_h + 4;
        if (!word_wrap) {
            float cx = x_of(caret);
            if (cx < scroll_x) scroll_x = kit_maxf(0, cx - 24);
            if (cx + cw > scroll_x + view_w - MARGIN * 2) scroll_x = cx + cw - (view_w - MARGIN * 2) + 24;
        }
        last_caret = caret;
        last_version = text_version;
    }
    if (word_wrap) scroll_x = 0;
    else {
        float widest = 0;
        for (size_t l = 0; l < line_count && l < 20000; ++l) widest = kit_maxf(widest, x_in_line(l, lines[l].end));
        scroll_x = kit_clampf(scroll_x, 0, kit_maxf(0, widest + cw - (view_w - 2 * MARGIN)));
    }
    scroll_y = kit_clampf(scroll_y, 0, kit_maxf(0, content - view_h));
    ui_fill(g, 0, 0, a->width, a->height, K.bg);
    ui_clip_push(g, 0, top, view_w, view_h);
    size_t first = (size_t)kit_maxf(0, (scroll_y - 8) / line_h);
    size_t s0 = sel_start(), s1 = sel_end();
    uint32_t sel_color = a->focused ? K.sel : K.border;
    for (size_t l = first; l < line_count; ++l) {
        float y = top + 8 + l * (float)line_h - scroll_y;
        if (y > bottom) break;
        float x0 = text_x - scroll_x;
        if (l == cl && !has_selection() && a->focused)
            ui_fill(g, 0, y, view_w, line_h, kit_mix(K.bg, K.surface, 0.55f));
        if (s1 > s0 && s0 <= lines[l].end && s1 > lines[l].start) {
            size_t from = s0 > lines[l].start ? s0 : lines[l].start, to = s1 < lines[l].end ? s1 : lines[l].end;
            float xa = x0 + x_in_line(l, from), xb = x0 + x_in_line(l, to);
            if (s1 > lines[l].end && lines[l].end < length && text[lines[l].end] == '\n') xb += cw;   /* selected newline */
            ui_fill(g, xa, y, kit_maxf(xb - xa, 0), line_h, sel_color);
        }
        float x = 0;
        for (size_t i = lines[l].start; i < lines[l].end; ++i) {
            float adv = step(i, x);
            float px = x0 + x;
            x += adv;
            if (px + adv < 0) continue;
            if (px > view_w) break;
            unsigned char c = (unsigned char)text[i];
            if (c <= ' ' || (c & 0xc0) == 0x80) continue;
            uint32_t cp = c;
            if (c >= 0xc0) { const char *p = text + i; cp = ui_utf8_next(&p); }
            ui_glyph_draw(g, body, cp, px, y + 2, K.text);
        }
    }
    if (!length && !modal) {
        ui_text(g, K.body, text_x, top + 8 + 2, K.faint, "Start typing, or press Ctrl+O to open a file");
    }
    if (a->focused && !modal && open_menu < 0) {
        int phase = ((now - last_input_us) < 530000) || (((now / 530000) & 1) == 0);
        if (phase) {
            float cx = text_x - scroll_x + x_of(caret), cy = top + caret_y - scroll_y;
            ui_fill(g, cx, cy + 1, 2, line_h - 2, K.accent);
        }
    }
    ui_clip_pop(g);
    kit_scrollbar(a, g, 800, (ui_rect){ a->width - SCROLL_W, top, SCROLL_W, view_h }, &scroll_y, content, view_h);
    if (status_bar) {
        size_t ln = 1, col = 1;
        for (size_t i = 0; i < caret && i < length; ++i) {
            if (text[i] == '\n') { ln++; col = 1; } else if (!is_cont(i) && text[i] != '\r') col++;
        }
        draw_status(g, bottom, ln, col);
    }
    if (modal) kit_input_restore(a, saved);
    draw_menu_bar(g);
    draw_menu_popup(g);
    draw_dialog(g);
    update_title();
    /* Caret blink / message expiry need a slow tick; nothing else repaints. */
    int need_tick = (a->focused && !modal) || dialog_open || (message[0] && now < message_until);
    a->redraw_interval_us = need_tick ? 265000 : 0;
}

int main(int argc, char **argv) {
    reserve(4096);
    text[0] = 0;
    if (ui_app_init(&app, "Untitled - Notes", 900, 640, 320, 200, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    if (argc > 1 && argv[1][0]) {
        if (load(argv[1])) { emuru_strlcpy(path, argv[1], sizeof(path)); update_title(); say("New file %s", argv[1]); }
    } else {
        update_title();
    }
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
