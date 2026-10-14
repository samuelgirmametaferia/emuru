/* Calculator — standard calculator with full keyboard input, repeat-equals,
 * percent that follows the pending operation, a history list (a side panel
 * when the window is wide, a toggle otherwise) and Ctrl+C / Ctrl+V.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <emuru/object.h>
#include "kit.h"

#define HISTORY_MAX 24
#define HISTORY_PANEL_W 280

static ui_app app;
static char entry[40] = "0";
static char expression[96];
static double accumulator, last_operand;
static char pending_op, last_op;
static int fresh = 1;          /* next digit replaces the entry */
static int error;
static char error_text[40];
static int just_equalled;
static struct { char line[64]; char result[40]; } history[HISTORY_MAX];
static int history_count;
static int show_history;
static const char *flash_key;
static uint64_t flash_until;

static double value(void) { return atof(entry); }

static void fail(const char *why) {
    error = 1;
    snprintf(error_text, sizeof(error_text), "%s", why);
}

static void set_value(double v) {
    if (v != v || v > 1e300 || v < -1e300) { fail("Overflow"); return; }
    if (v == floor(v) && fabs(v) < 1e15) snprintf(entry, sizeof(entry), "%.0f", v);
    else if (fabs(v) >= 1e15 || (fabs(v) < 1e-9 && v != 0)) snprintf(entry, sizeof(entry), "%.10g", v);
    else snprintf(entry, sizeof(entry), "%.12g", v);
    if (!strcmp(entry, "-0")) strcpy(entry, "0");
}

static void clear_error(void) {
    if (!error) return;
    error = 0;
    strcpy(entry, "0");
    fresh = 1;
}

static double apply(double a, char op, double b) {
    switch (op) {
    case '+': return a + b;
    case '-': return a - b;
    case '*': return a * b;
    case '/': if (b == 0) { fail(a == 0 ? "Result is undefined" : "Cannot divide by zero"); return 0; } return a / b;
    }
    return b;
}

static void digit(char d) {
    clear_error();
    if (just_equalled) { just_equalled = 0; accumulator = 0; pending_op = 0; expression[0] = 0; }
    size_t n = strlen(entry);
    if (fresh) {
        if (d == '.') strcpy(entry, "0.");
        else { entry[0] = d; entry[1] = 0; }
        fresh = 0;
        return;
    }
    int digits = 0;
    for (size_t i = 0; i < n; ++i) if (entry[i] >= '0' && entry[i] <= '9') digits++;
    if (digits >= 16) return;
    if (d == '.' && strchr(entry, '.')) return;
    if (!strcmp(entry, "0") && d != '.') { entry[0] = d; return; }
    if (!strcmp(entry, "-0") && d != '.') { entry[1] = d; return; }
    entry[n] = d; entry[n + 1] = 0;
}

static void operate(char op) {
    if (error) return;
    just_equalled = 0;
    if (pending_op && !fresh) {
        accumulator = apply(accumulator, pending_op, value());
        if (error) { expression[0] = 0; pending_op = 0; return; }
        set_value(accumulator);
    } else if (!pending_op) accumulator = value();
    pending_op = op;
    fresh = 1;
    char num[40];
    snprintf(num, sizeof(num), "%.14g", accumulator);
    snprintf(expression, sizeof(expression), "%s %c", num, op == '*' ? 'x' : op);
}

static void remember(const char *line, const char *result) {
    if (history_count == HISTORY_MAX) { memmove(history, history + 1, sizeof(history[0]) * (HISTORY_MAX - 1)); history_count--; }
    snprintf(history[history_count].line, sizeof(history[0].line), "%s", line);
    snprintf(history[history_count].result, sizeof(history[0].result), "%s", result);
    history_count++;
}

static void equals(void) {
    if (error) return;
    double b, a;
    char op;
    if (pending_op) { a = accumulator; op = pending_op; b = fresh ? (just_equalled ? last_operand : value()) : value(); }
    else if (last_op) { a = value(); op = last_op; b = last_operand; }   /* repeat the last operation */
    else { expression[0] = 0; return; }
    double result = apply(a, op, b);
    if (error) { expression[0] = 0; pending_op = 0; fresh = 1; return; }
    char line[64], an[24], bn[24];
    snprintf(an, sizeof(an), "%.12g", a);
    snprintf(bn, sizeof(bn), "%.12g", b);
    snprintf(line, sizeof(line), "%s %c %s =", an, op == '*' ? 'x' : op, bn);
    set_value(result);
    if (!error) remember(line, entry);
    snprintf(expression, sizeof(expression), "%s", line);
    last_op = op;
    last_operand = b;
    accumulator = result;
    pending_op = 0;
    fresh = 1;
    just_equalled = 1;
}

static void clear_entry(void) { strcpy(entry, "0"); fresh = 1; error = 0; }
static void clear_all(void) { clear_entry(); accumulator = 0; pending_op = 0; expression[0] = 0; just_equalled = 0; last_op = 0; }

static void press(const char *key) {
    if (key[0] >= '0' && key[0] <= '9') digit(key[0]);
    else if (!strcmp(key, ".")) digit('.');
    else if (!strcmp(key, "+") || !strcmp(key, "-") || !strcmp(key, "x") || !strcmp(key, "/")) operate(key[0] == 'x' ? '*' : key[0]);
    else if (!strcmp(key, "=")) equals();
    else if (!strcmp(key, "C")) clear_all();
    else if (!strcmp(key, "CE")) { if (just_equalled) clear_all(); else clear_entry(); }
    else if (error) return;
    else if (!strcmp(key, "<")) {
        if (just_equalled || fresh) return;
        size_t n = strlen(entry);
        if (n > 1 && !(n == 2 && entry[0] == '-')) entry[n - 1] = 0; else { strcpy(entry, "0"); fresh = 1; }
    } else if (!strcmp(key, "+/-")) {
        if (strcmp(entry, "0")) {
            if (entry[0] == '-') memmove(entry, entry + 1, strlen(entry));
            else { memmove(entry + 1, entry, strlen(entry) + 1); entry[0] = '-'; }
        }
        if (just_equalled) { accumulator = value(); }
    } else if (!strcmp(key, "%")) {
        double v = value();
        if (pending_op == '+' || pending_op == '-') v = accumulator * v / 100.0;
        else v = v / 100.0;
        set_value(v);
        fresh = 0;
    } else if (!strcmp(key, "1/x")) {
        double v = value();
        if (v == 0) fail("Cannot divide by zero"); else set_value(1 / v);
        fresh = 1;
    } else if (!strcmp(key, "x2")) {
        set_value(value() * value());
        fresh = 1;
    } else if (!strcmp(key, "sqrt")) {
        double v = value();
        if (v < 0) fail("Invalid input"); else set_value(sqrt(v));
        fresh = 1;
    }
}

static void copy_result(void) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), "/home/system/.clipboard",
                             EMURU_OPEN_WRITE | EMURU_OPEN_CREATE | EMURU_OPEN_TRUNCATE, &f) < 0) return;
    emuru_file_write(f, 0, entry, strlen(entry));
    emuru_object_close(f.token);
}
static void paste_number(void) {
    emuru_file f;
    if (emuru_namespace_open(emuru_root_namespace(), "/home/system/.clipboard", EMURU_OPEN_READ, &f) < 0) return;
    char buf[48] = "";
    long n = emuru_file_read(f, 0, buf, sizeof(buf) - 1);
    emuru_object_close(f.token);
    if (n <= 0) return;
    buf[n] = 0;
    char *end;
    double v = strtod(buf, &end);
    if (end == buf) return;
    clear_error();
    just_equalled = 0;
    set_value(v);
    fresh = 0;
}

static void flash(const char *k) { flash_key = k; flash_until = emuru_time_us() + 140000; }

static void event(ui_app *a, const emuru_event *e) {
    (void)a;
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    uint32_t c = e->text;
    if ((e->modifiers & EMURU_MOD_CTRL)) {
        if (e->code == 46) copy_result();
        else if (e->code == 47) paste_number();
        return;
    }
    static char digit_key[2];
    if (c >= '0' && c <= '9') { digit_key[0] = (char)c; digit_key[1] = 0; press(digit_key); flash(digit_key); }
    else if (c == '.' || c == ',') { press("."); flash("."); }
    else if (c == '+') { press("+"); flash("+"); }
    else if (c == '-') { press("-"); flash("-"); }
    else if (c == '*' || c == 'x' || c == 'X') { press("x"); flash("x"); }
    else if (c == '/') { press("/"); flash("/"); }
    else if (c == '%') { press("%"); flash("%"); }
    else if (c == '@') { press("sqrt"); flash("sqrt"); }
    else if (c == 'r' || c == 'R') { press("1/x"); flash("1/x"); }
    else if (c == 'n' || c == 'N') { press("+/-"); flash("+/-"); }
    else if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER || c == '=') { press("="); flash("="); }
    else if (e->code == EMURU_KEY_BACKSPACE) { press("<"); flash("<"); }
    else if (e->code == EMURU_KEY_ESC) { press("C"); flash("C"); }
    else if (e->code == EMURU_KEY_DELETE) { press("CE"); flash("CE"); }
}

/* "1234567.89" -> "1,234,567.89" */
static void group_digits(const char *in, char *out, size_t n) {
    const char *p = in;
    size_t o = 0;
    if (*p == '-') { out[o++] = *p++; }
    const char *dot = strchr(p, '.');
    const char *exp = strpbrk(p, "eE");
    size_t int_len = dot ? (size_t)(dot - p) : exp ? (size_t)(exp - p) : strlen(p);
    for (size_t i = 0; i < int_len && o + 2 < n; ++i) {
        out[o++] = p[i];
        size_t left = int_len - i - 1;
        if (left && left % 3 == 0) out[o++] = ',';
    }
    while (p[int_len] && o + 1 < n) out[o++] = p[int_len++];
    out[o] = 0;
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    int wide = w >= 640;
    float panel_w = wide ? HISTORY_PANEL_W : 0;
    float cw_ = w - panel_w;                    /* calculator column */
    uint64_t now = emuru_time_us();
    if (flash_key && now >= flash_until) flash_key = 0;
    ui_fill(g, 0, 0, w, h, K.bg);

    /* Header: mode label + history toggle. */
    ui_text_box(g, K.small, (ui_rect){ KIT_PAD, 0, 160, 40 }, 0, K.dim, "Standard");
    if (!wide) {
        if (kit_icon_button(a, g, 90, (ui_rect){ cw_ - 40, 4, 32, 32 }, ICON_REFRESH, 1, show_history)) show_history = !show_history;
    }
    /* Display: expression (small) over the entry (large, auto-fit). */
    float key_min = kit_minf(cw_, h) ;
    float disp_h = kit_clampf(h * 0.24f, 88, 200);
    char shown[64], grouped[80];
    if (error) snprintf(shown, sizeof(shown), "%s", error_text);
    else { snprintf(shown, sizeof(shown), "%s", entry); }
    if (error) snprintf(grouped, sizeof(grouped), "%s", shown); else group_digits(shown, grouped, sizeof(grouped));
    static const int sizes[] = { 56, 48, 40, 32, 28, 24, 20, 16 };
    float avail = cw_ - 2 * KIT_PAD;
    ui_font *big = ui_font_get("display", 16);
    int start = disp_h > 140 ? 0 : disp_h > 110 ? 2 : 3;
    if (error) start = 5;
    for (int i = start; i < 8; ++i) {
        big = ui_font_get("display", sizes[i]);
        if (ui_text_width(big, grouped) <= avail) break;
    }
    kit_label(g, K.small, (ui_rect){ KIT_PAD, 36, avail, 24 }, 2, K.dim, expression);
    ui_text_box(g, big, (ui_rect){ KIT_PAD, 56, avail, disp_h - 40 }, 2, error ? K.danger : K.text, grouped);
    (void)key_min;

    float top = 40 + disp_h;
    float gap = 4, margin = 8;
    if (show_history && !wide) {
        /* History replaces the keypad on narrow windows. */
        ui_fill(g, 0, top, cw_, h - top, K.surface);
        ui_text(g, K.bold, KIT_PAD, top + 8, K.text, "History");
        if (kit_button(a, g, 91, (ui_rect){ cw_ - KIT_PAD - 72, top + 4, 72, 28 }, "Clear", KIT_BUTTON)) history_count = 0;
        float y = top + 40;
        if (!history_count) ui_text_box(g, K.body, (ui_rect){ 0, y + 16, cw_, 24 }, 1, K.dim, "There is no history yet");
        for (int i = history_count - 1; i >= 0 && y + 56 <= h; --i, y += 56) {
            ui_rect r = { 0, y, cw_, 56 };
            int over = ui_inside(a, r);
            if (over) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
            kit_label(g, K.small, (ui_rect){ KIT_PAD, y + 4, cw_ - 2 * KIT_PAD, 20 }, 2, K.dim, history[i].line);
            ui_text_box(g, ui_font_get("display", 24), (ui_rect){ KIT_PAD, y + 22, cw_ - 2 * KIT_PAD, 32 }, 2, K.text, history[i].result);
            if (over && a->mouse_pressed) { clear_error(); strcpy(entry, history[i].result); fresh = 0; just_equalled = 0; show_history = 0; }
        }
        return;
    }

    static const char *keys[6][4] = {
        { "%", "CE", "C", "<" }, { "1/x", "x2", "sqrt", "/" }, { "7", "8", "9", "x" },
        { "4", "5", "6", "-" }, { "1", "2", "3", "+" }, { "+/-", "0", ".", "=" },
    };
    float bw = (cw_ - margin * 2 - gap * 3) / 4, bh = (h - top - margin - gap * 5) / 6;
    if (bh < 24) bh = 24;
    int key_px = (int)kit_clampf(kit_minf(bw, bh) * 0.34f, 14, 28);
    ui_font *f_num = ui_font_get("ui-bold", key_px), *f_op = ui_font_get("ui", key_px - 2 > 12 ? key_px - 2 : 12);
    uint32_t num_base = kit_mix(K.surface, K.text, 0.10f), op_base = K.surface;
    for (int r = 0; r < 6; ++r)
        for (int c = 0; c < 4; ++c) {
            const char *k = keys[r][c];
            ui_rect rc = { margin + c * (bw + gap), top + r * (bh + gap), bw, bh };
            int num = (k[0] >= '0' && k[0] <= '9' && !k[1]) || !strcmp(k, ".") || !strcmp(k, "+/-");
            int equal = !strcmp(k, "=");
            int is_op = pending_op && ((!strcmp(k, "+") && pending_op == '+') || (!strcmp(k, "-") && pending_op == '-') ||
                                       (!strcmp(k, "x") && pending_op == '*') || (!strcmp(k, "/") && pending_op == '/')) && fresh;
            int over = ui_inside(a, rc);
            uintptr_t id = 100 + r * 4 + c;
            if (over && a->mouse_pressed) a->active = id;
            int pressed = a->active == id && a->mouse_down && over;
            int clicked = a->active == id && a->mouse_released && over;
            int flashed = flash_key && !strcmp(flash_key, k);
            uint32_t base = equal ? K.accent : num ? num_base : op_base;
            uint32_t col = base;
            if (pressed || flashed) col = kit_mix(base, equal ? K.bg : K.accent, equal ? 0.3f : 0.35f);
            else if (over) col = kit_mix(base, K.text, 0.12f);
            kit_box(g, rc, col);
            if (is_op) ui_border(g, rc.x, rc.y, rc.w, rc.h, 2, K.accent);
            const char *label = k;
            if (!strcmp(k, "<")) label = "\xe2\x8c\xab";
            if (!strcmp(k, "x")) label = "\xc3\x97";
            if (!strcmp(k, "/")) label = "\xc3\xb7";
            if (!strcmp(k, "x2")) label = "x\xc2\xb2";
            if (!strcmp(k, "sqrt")) label = "\xe2\x88\x9a" "x";
            if (!strcmp(k, "-")) label = "\xe2\x88\x92";
            uint32_t tc = equal ? K.accent_text : K.text;
            ui_font *f = num ? f_num : f_op;
            /* Glyphs missing from the UI font fall back to ASCII. */
            if (!ui_font_glyph(f, 0x232b) && !strcmp(k, "<")) label = "<-";
            if (!ui_font_glyph(f, 0x221a) && !strcmp(k, "sqrt")) label = "sqrt";
            if (!ui_font_glyph(f, 0x2212) && !strcmp(k, "-")) label = "-";
            ui_text_box(g, f, rc, 1, tc, label);
            if (clicked) press(k);
        }
    /* History panel (wide windows). */
    if (wide) {
        float px = cw_;
        ui_fill(g, px, 0, panel_w, h, K.surface);
        ui_fill(g, px, 0, 1, h, K.border);
        ui_text(g, K.bold, px + KIT_PAD, 12, K.text, "History");
        if (history_count && kit_button(a, g, 91, (ui_rect){ px + panel_w - KIT_PAD - 72, 8, 72, 28 }, "Clear", KIT_BUTTON)) history_count = 0;
        float y = 48;
        if (!history_count) ui_text_box(g, K.body, (ui_rect){ px, y + 16, panel_w, 24 }, 1, K.dim, "There is no history yet");
        for (int i = history_count - 1; i >= 0 && y + 56 <= h; --i, y += 56) {
            ui_rect r = { px + 1, y, panel_w - 1, 56 };
            int over = ui_inside(a, r);
            if (over) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
            kit_label(g, K.small, (ui_rect){ px + KIT_PAD, y + 4, panel_w - 2 * KIT_PAD, 20 }, 2, K.dim, history[i].line);
            ui_text_box(g, ui_font_get("display", 24), (ui_rect){ px + KIT_PAD, y + 22, panel_w - 2 * KIT_PAD, 32 }, 2, K.text, history[i].result);
            if (over && a->mouse_pressed) { clear_error(); strcpy(entry, history[i].result); fresh = 0; just_equalled = 0; }
        }
    }
    a->redraw_interval_us = flash_key ? 70000 : 0;
}

int main(void) {
    if (ui_app_init(&app, "Calculator", 340, 520, 240, 360, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
