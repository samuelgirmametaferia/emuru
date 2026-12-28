/* About Emuru: what this system is, who builds it, and the machine it runs on.
 * Drawn with the active rice's theme tokens, so it belongs to every desktop. */
#include <stdio.h>
#include <string.h>
#include <emuru/object.h>
#include "../ui/ui.h"

static ui_font *f_mark, *f_body, *f_small;

/* Wraps `text` to `width`, one line per row; returns the y after the block. */
static float wrapped(ui_gfx *g, const ui_font *f, float x, float y, float width, uint32_t color, const char *text) {
    const char *line = text;
    while (*line) {
        const char *end = line, *cut = 0;
        while (*end) {
            const char *next = end;
            while (*next && *next != ' ') ++next;
            if (ui_text_width_n(f, line, (size_t)(next - line)) > width && cut) break;
            cut = next;
            end = *next ? next + 1 : next;
        }
        if (!cut) cut = end;
        ui_text_n(g, f, x, y, color, line, (size_t)(cut - line));
        y += f->line_height;
        line = *cut ? cut + 1 : cut;
    }
    return y;
}

static void draw(ui_app *app, ui_gfx *g) {
    const ui_theme *t = ui_theme_get();
    float w = (float)app->width, h = (float)app->height, pad = 32;
    ui_fill(g, 0, 0, w, h, t->bg);
    ui_text(g, f_mark, pad, pad - 6, t->accent, "emuru");
    float y = pad + f_mark->line_height + 8;
    y = wrapped(g, f_body, pad, y, w - pad * 2, t->text,
                "Emuru is an operating system whose construction began in 2023 by Samuel Girma.");
    y += 18;
    ui_fill(g, pad, y, w - pad * 2, 1, t->border);
    y += 16;
    emuru_system_info s;
    char line[128];
    if (emuru_system_query(&s) == 0) {
        snprintf(line, sizeof(line), "%u CPU%s  \xc2\xb7  %llu MiB memory  \xc2\xb7  %u processes", s.cpus, s.cpus == 1 ? "" : "s",
                 (unsigned long long)(s.memory_total >> 20), s.processes);
        ui_text(g, f_small, pad, y, t->dim, line);
        y += f_small->line_height + 4;
    }
    ui_text(g, f_small, pad, y, t->dim, "A capability kernel in Rust, a native userspace in C, drawn by Rayleigh.");
    (void)h;
}

int main(void) {
    ui_app app;
    if (ui_app_init(&app, "About Emuru", 560, 300, 440, 260, 0)) return 1;
    f_mark = ui_font_get("ui-bold", 40);
    f_body = ui_font_get("ui", 18);
    f_small = ui_font_get("ui", 13);
    app.draw = draw;
    ui_app_run(&app);
    return 0;
}
