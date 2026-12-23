/* File Explorer — browse ObjectFS, open files in the matching app, create,
 * delete, and lock or unlock folders and files through ark guards. Back / forward / up history, an editable address bar, sortable
 * columns, keyboard navigation. The sidebar and the Type column fold away on
 * narrow windows.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emuru/object.h>
#include <emuru/ark.h>
#include <emuru/bootstrap.h>
#include "kit.h"
#include "../ui/desk.h"

#define MAX_ENTRIES 512
#define TOOLBAR_H 48
#define HEADER_H 32
#define STATUS_H 28
#define SIDE_W 176
#define ROW_H 32
#define SCROLL_W 12
#define HISTORY_DEPTH 16

typedef struct { char name[128]; int dir; unsigned long long size; } item;

static ui_app app;
static char cwd[160] = "/home/system";
static item items[MAX_ENTRIES];
static int count, selected = -1;
static float scroll_y;
static char back_stack[HISTORY_DEPTH][160], fwd_stack[HISTORY_DEPTH][160];
static int back_depth, fwd_depth;
static char status[128];
static int sort_key, sort_desc;            /* 0 name, 1 type, 2 size */
static int dialog;                         /* 0 none, 1 new folder, 2 confirm delete */
static char new_name[96];
static char dialog_error[96];
static int editing_path;
static char path_edit[160];
static char pending_go[160];               /* navigation requested while drawing */
static int pending_open = -1;
static int want_scroll_selected;
/* Ark guards, refreshed with each listing: "path\tops=...\trule=...\tmembers=..." lines. */
static char guards[4096];

static void load_guards(void) {
    guards[0] = 0;
    if (emuru_env()->ark) emuru_ark_simple(ARK_GUARD_LIST, 0, 0, 0, guards, sizeof(guards));
}

/* Exact guard on `path`, or 0. Returns the members field in `who`. */
static int guarded(const char *path, char *who, size_t n) {
    size_t len = strlen(path);
    for (const char *p = guards; *p;) {
        size_t line = strcspn(p, "\n");
        if (line > len && !strncmp(p, path, len) && p[len] == '\t') {
            const char *m = strstr(p, "members=");
            if (who && n) {
                size_t k = m && m < p + line ? strcspn(m + 8, "\t\n") : 0;
                snprintf(who, n, "%.*s", (int)k, m ? m + 8 : "");
            }
            return 1;
        }
        p += line;
        if (*p) ++p;
    }
    return 0;
}

static const char *ext_of(const char *n) {
    const char *dot = strrchr(n, '.');
    return dot && dot != n && dot[1] ? dot + 1 : "";
}

static desk_app apps[DESK_MAX_APPS];
static int app_count;

static void type_label(const item *it, char *out, size_t n) {
    if (it->dir) { snprintf(out, n, "Folder"); return; }
    const char *e = ext_of(it->name);
    if (!*e) { snprintf(out, n, "File"); return; }
    size_t i = 0;
    for (; e[i] && i < 8; ++i) out[i] = (char)((e[i] >= 'a' && e[i] <= 'z') ? e[i] - 32 : e[i]);
    snprintf(out + i, n - i, " file");
}

static int cmp(const void *a, const void *b) {
    const item *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;     /* folders always first */
    int r = 0;
    if (sort_key == 2 && !x->dir) r = x->size < y->size ? -1 : x->size > y->size ? 1 : 0;
    else if (sort_key == 1) r = emuru_strcasecmp(ext_of(x->name), ext_of(y->name));
    if (!r) r = emuru_strcasecmp(x->name, y->name);
    return sort_desc ? -r : r;
}

static void refresh_keep(const char *keep) {
    static emuru_entry raw[MAX_ENTRIES];
    long n = emuru_namespace_list(emuru_root_namespace(), cwd, raw, MAX_ENTRIES);
    count = 0;
    for (long i = 0; i < n && count < MAX_ENTRIES; ++i) {
        if (raw[i].name[0] == '.') continue;
        item *it = &items[count++];
        emuru_strlcpy(it->name, raw[i].name, sizeof(it->name));
        it->dir = raw[i].kind == EMURU_ENTRY_DIRECTORY;
        it->size = raw[i].size;
    }
    qsort(items, (size_t)count, sizeof(items[0]), cmp);
    load_guards();
    selected = -1;
    if (keep) for (int i = 0; i < count; ++i) if (!strcmp(items[i].name, keep)) selected = i;
    if (selected < 0) scroll_y = 0; else want_scroll_selected = 1;
    char title[200];
    const char *base = strrchr(cwd, '/');
    snprintf(title, sizeof(title), "%s - Files", (base && strcmp(cwd, "/")) ? base + 1 : "This PC");
    emuru_window_set_title(app.window, title);
}
static void refresh(void) { refresh_keep(0); }

static void push(char stack[][160], int *depth, const char *p) {
    if (*depth == HISTORY_DEPTH) { memmove(stack[0], stack[1], (HISTORY_DEPTH - 1) * 160); (*depth)--; }
    emuru_strlcpy(stack[(*depth)++], p, 160);
}

static void go(const char *p) {
    if (!strcmp(p, cwd)) { refresh(); return; }
    push(back_stack, &back_depth, cwd);
    fwd_depth = 0;
    emuru_strlcpy(cwd, p, sizeof(cwd));
    status[0] = 0;
    refresh();
}
static void go_back(void) {
    if (!back_depth) return;
    push(fwd_stack, &fwd_depth, cwd);
    emuru_strlcpy(cwd, back_stack[--back_depth], sizeof(cwd));
    refresh();
}
static void go_forward(void) {
    if (!fwd_depth) return;
    push(back_stack, &back_depth, cwd);
    emuru_strlcpy(cwd, fwd_stack[--fwd_depth], sizeof(cwd));
    refresh();
}
static void go_up(void) {
    if (!strcmp(cwd, "/")) return;
    char p[160], leaf[128];
    emuru_strlcpy(p, cwd, sizeof(p));
    char *s = strrchr(p, '/');
    if (!s) return;
    emuru_strlcpy(leaf, s + 1, sizeof(leaf));
    if (s == p) p[1] = 0; else *s = 0;
    push(back_stack, &back_depth, cwd);
    fwd_depth = 0;
    emuru_strlcpy(cwd, p, sizeof(cwd));
    refresh_keep(leaf);                 /* keep the folder we came from selected */
}

static void join(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s%s%s", cwd, strcmp(cwd, "/") ? "/" : "", name);
}

static void open_entry(int i) {
    char path[300];
    join(path, sizeof(path), items[i].name);
    if (items[i].dir) { emuru_strlcpy(pending_go, path, sizeof(pending_go)); return; }
    const char *n = items[i].name;
    emuru_process p;
    long r;
    int program = (!strncmp(cwd, "/system/bin", 11) || !strncmp(cwd, "/system/apps", 12)) && !strchr(n, '.');
    if (program) {
        emuru_pipe none = { 0 };
        r = emuru_process_spawn(path, "", EMURU_GRANT_FILES_READ | EMURU_GRANT_GPU, none, &p);
    } else {
        /* The app that declared this extension in its manifest opens it, with
         * the grants it declared (desk.h). */
        r = desk_open_file(path, &p);
    }
    if (r >= 0) {
        emuru_object_close(p.output.token);
        if (p.control) emuru_object_close(p.control);
        snprintf(status, sizeof(status), "Opened %s", n);
    } else snprintf(status, sizeof(status), "No app opens %s", n);
}

static void create_folder(void) {
    if (!new_name[0]) { snprintf(dialog_error, sizeof(dialog_error), "Enter a folder name"); return; }
    if (strchr(new_name, '/')) { snprintf(dialog_error, sizeof(dialog_error), "Names cannot contain /"); return; }
    char p[300];
    join(p, sizeof(p), new_name);
    if (emuru_namespace_is_directory(emuru_root_namespace(), p) == 1) {
        snprintf(dialog_error, sizeof(dialog_error), "\"%s\" already exists", new_name);
        return;
    }
    if (emuru_namespace_create_directory(emuru_root_namespace(), p) < 0) {
        snprintf(dialog_error, sizeof(dialog_error), "Cannot create a folder here");
        return;
    }
    dialog = 0;
    char keep[128];
    emuru_strlcpy(keep, new_name, sizeof(keep));
    refresh_keep(keep);
    snprintf(status, sizeof(status), "Created folder %s", keep);
}

static void delete_selected(void) {
    if (selected < 0) return;
    char p[300], name[128];
    emuru_strlcpy(name, items[selected].name, sizeof(name));
    join(p, sizeof(p), name);
    if (emuru_namespace_delete(emuru_root_namespace(), p) < 0)
        snprintf(status, sizeof(status), "Cannot delete %s (folders must be empty)", name);
    else snprintf(status, sizeof(status), "Deleted %s", name);
    int keep = selected;
    refresh();
    if (keep < count) selected = keep; else selected = count - 1;
}

static void begin_edit_path(void) {
    editing_path = 1;
    emuru_strlcpy(path_edit, cwd, sizeof(path_edit));
}

static void event(ui_app *a, const emuru_event *e) {
    if (e->kind == EMURU_EVENT_WHEEL) { if (!dialog) scroll_y -= e->value * ROW_H * 2; return; }
    if (e->kind != EMURU_EVENT_KEY || !e->value) return;
    int alt = (e->modifiers & EMURU_MOD_ALT) != 0, ctrl = (e->modifiers & EMURU_MOD_CTRL) != 0;
    if (dialog == 1) {
        if (e->code == EMURU_KEY_ESC) dialog = 0;
        else if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) create_folder();
        return;                                   /* typing is handled by the text field */
    }
    if (dialog == 2) {
        if (e->code == EMURU_KEY_ESC) dialog = 0;
        else if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) { dialog = 0; delete_selected(); }
        return;
    }
    if (editing_path) {
        if (e->code == EMURU_KEY_ESC) { editing_path = 0; a->keyboard_focus = 0; }
        else if (e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) {
            size_t n = strlen(path_edit);
            while (n > 1 && path_edit[n - 1] == '/') path_edit[--n] = 0;
            if (emuru_namespace_is_directory(emuru_root_namespace(), path_edit) == 1) {
                emuru_strlcpy(pending_go, path_edit, sizeof(pending_go));
                editing_path = 0;
                a->keyboard_focus = 0;
            } else snprintf(status, sizeof(status), "\"%s\" is not a folder", path_edit);
        }
        return;
    }
    if (alt && e->code == EMURU_KEY_LEFT) go_back();
    else if (alt && e->code == EMURU_KEY_RIGHT) go_forward();
    else if (alt && e->code == EMURU_KEY_UP) go_up();
    else if (e->code == EMURU_KEY_BACKSPACE) go_up();
    else if (ctrl && e->code == 38 /* L */) begin_edit_path();
    else if (ctrl && e->code == 49 /* N */) { dialog = 1; new_name[0] = 0; dialog_error[0] = 0; }
    else if ((e->code == EMURU_KEY_ENTER || e->code == EMURU_KEY_KPENTER) && selected >= 0) pending_open = selected;
    else if (e->code == EMURU_KEY_DOWN) { if (selected + 1 < count) selected++; else if (selected < 0 && count) selected = 0; want_scroll_selected = 1; }
    else if (e->code == EMURU_KEY_UP) { if (selected > 0) selected--; want_scroll_selected = 1; }
    else if (e->code == EMURU_KEY_HOME && count) { selected = 0; want_scroll_selected = 1; }
    else if (e->code == EMURU_KEY_END && count) { selected = count - 1; want_scroll_selected = 1; }
    else if (e->code == EMURU_KEY_PAGEDOWN && count) {
        int step = (int)((a->height - TOOLBAR_H - HEADER_H - STATUS_H) / ROW_H) - 1;
        selected = selected + step >= count ? count - 1 : selected + (step > 0 ? step : 1);
        want_scroll_selected = 1;
    } else if (e->code == EMURU_KEY_PAGEUP && count) {
        int step = (int)((a->height - TOOLBAR_H - HEADER_H - STATUS_H) / ROW_H) - 1;
        selected = selected - step < 0 ? 0 : selected - (step > 0 ? step : 1);
        want_scroll_selected = 1;
    } else if (e->code == EMURU_KEY_DELETE && selected >= 0) dialog = 2;
    else if (e->code == EMURU_KEY_F5) refresh();
}

static void draw_sort_header(ui_gfx *g, ui_rect r, const char *label, int key, int align) {
    int over = ui_inside(&app, r);
    if (over) ui_fill(g, r.x, r.y, r.w, r.h, K.hover);
    if (over && app.mouse_pressed) {
        if (sort_key == key) sort_desc = !sort_desc; else { sort_key = key; sort_desc = 0; }
        int keep = selected;
        char name[128] = "";
        if (keep >= 0) emuru_strlcpy(name, items[keep].name, sizeof(name));
        qsort(items, (size_t)count, sizeof(items[0]), cmp);
        selected = -1;
        for (int i = 0; i < count; ++i) if (name[0] && !strcmp(items[i].name, name)) selected = i;
    }
    ui_rect t = { r.x + 8, r.y, r.w - 16, r.h };
    float tw = ui_text_width(K.small, label);
    ui_text_box(g, K.small, t, align, sort_key == key ? K.text : K.dim, label);
    if (sort_key == key) {
        float ax = align == 2 ? t.x + t.w - tw - 18 : t.x + tw + 4;
        ui_icon(g, ui_font_get("icons", 16), sort_desc ? ICON_EXPAND : ICON_CHEVRON_UP,
                (ui_rect){ ax, r.y, 16, r.h }, K.dim);
    }
}

static void draw(ui_app *a, ui_gfx *g) {
    float w = (float)a->width, h = (float)a->height;
    int modal = dialog != 0;
    {   /* status messages are transient */
        static char shown[128];
        static uint64_t until;
        uint64_t now = emuru_time_us();
        if (strcmp(shown, status)) { emuru_strlcpy(shown, status, sizeof(shown)); until = now + 4000000; }
        else if (status[0] && now > until) { status[0] = 0; shown[0] = 0; }
    }
    kit_input saved = {0};
    if (modal) saved = kit_input_block(a);
    int show_side = w >= 520;
    int show_type = w >= (show_side ? 700 : 460);
    float side = show_side ? SIDE_W : 0;

    ui_fill(g, 0, 0, w, h, K.bg);
    /* ---- toolbar ---- */
    ui_fill(g, 0, 0, w, TOOLBAR_H, K.panel);
    ui_fill(g, 0, TOOLBAR_H - 1, w, 1, K.border);
    float bx = 8, by = (TOOLBAR_H - 32) / 2;
    if (kit_icon_button(a, g, 10, (ui_rect){ bx, by, 32, 32 }, ICON_BACK, back_depth > 0, 0)) go_back();
    if (kit_icon_button(a, g, 11, (ui_rect){ bx + 36, by, 32, 32 }, ICON_FORWARD, fwd_depth > 0, 0)) go_forward();
    if (kit_icon_button(a, g, 12, (ui_rect){ bx + 72, by, 32, 32 }, ICON_UP, strcmp(cwd, "/") != 0, 0)) go_up();
    if (kit_icon_button(a, g, 13, (ui_rect){ bx + 108, by, 32, 32 }, ICON_REFRESH, 1, 0)) refresh();
    float new_w = w >= 520 ? 128 : 32;
    ui_rect nf = { w - 8 - new_w, by, new_w, 32 };
    /* Lock / Unlock the selection (or this folder): an ark guard. Locking
     * needs write access here; unlocking needs the guard's own approval,
     * which by default is you, elevated (Settings > Users & Security). */
    char target[300];
    if (selected >= 0 && selected < count) join(target, sizeof(target), items[selected].name);
    else emuru_strlcpy(target, cwd, sizeof(target));
    int locked = guarded(target, 0, 0);
    float lock_w = w >= 520 ? 104 : 32;
    ui_rect lk = { nf.x - 8 - lock_w, by, lock_w, 32 };
    if (emuru_env()->ark && strncmp(target, "/system", 7) &&
        kit_button_ex(a, g, 16, lk, lock_w > 40 ? (locked ? "Unlock" : "Lock") : 0, ICON_LOCK, KIT_BUTTON, 1, locked)) {
        char reply[256];
        long r = emuru_ark_simple(locked ? ARK_GUARD_CLEAR : ARK_GUARD_SET, 0, target, "", reply, sizeof(reply));
        size_t n = strlen(reply);
        while (n && reply[n - 1] == '\n') reply[--n] = 0;
        snprintf(status, sizeof(status), "%s", r < 0 && !reply[0] ? "denied by ark" : reply);
        load_guards();
    }
    ui_rect bar = { bx + 148, by, lk.x - 8 - (bx + 148), 32 };
    if (bar.w < 60) bar.w = 60;
    if (editing_path) {
        a->keyboard_focus = 14;
        kit_field(a, g, 14, bar, path_edit, sizeof(path_edit), "Path", 1);
        if (a->mouse_pressed && !ui_inside(a, bar)) { editing_path = 0; a->keyboard_focus = 0; }
    } else {
        int over = ui_inside(a, bar);
        kit_box(g, bar, over ? K.hover : K.bg);
        ui_border(g, bar.x, bar.y, bar.w, bar.h, 1, over ? K.dim : K.border);
        ui_icon(g, K.icons, ICON_FOLDER, (ui_rect){ bar.x + 4, bar.y, 28, bar.h }, K.warn);
        kit_label(g, K.body, (ui_rect){ bar.x + 36, bar.y, bar.w - 44, bar.h }, 0, K.text, cwd);
        if (over && a->mouse_pressed) begin_edit_path();
    }
    if (kit_button_ex(a, g, 15, nf, new_w > 40 ? "New folder" : 0, ICON_ADD, KIT_BUTTON, 1, 0)) {
        dialog = 1; new_name[0] = 0; dialog_error[0] = 0;
    }

    float body_y = TOOLBAR_H, body_h = h - TOOLBAR_H - STATUS_H;
    /* ---- sidebar ---- */
    if (show_side) {
        ui_fill(g, 0, body_y, side, body_h, K.surface);
        ui_fill(g, side - 1, body_y, 1, body_h, K.border);
        static char home[160], docs[180], pics[180], agents[180];
        if (!home[0]) {
            emuru_strlcpy(home, ui_home(), sizeof(home));
            ui_home_path(docs, sizeof(docs), "Documents");
            ui_home_path(pics, sizeof(pics), "Pictures");
            ui_home_path(agents, sizeof(agents), "agents");
        }
        const struct { const char *label, *path; uint32_t icon; } places[] = {
            { "Home", home, ICON_HOME }, { "Documents", docs, ICON_DOCUMENT },
            { "Pictures", pics, ICON_IMAGE }, { "Agents", agents, ICON_MEMORY },
            { "Data", "/data", ICON_STORAGE }, { "System", "/system", ICON_SETTINGS }, { "Apps", "/system/apps", ICON_APPS },
        };
        ui_text_box(g, K.small, (ui_rect){ 16, body_y + 8, side - 32, 24 }, 0, K.dim, "QUICK ACCESS");
        for (int i = 0; i < 7; ++i) {
            ui_rect r = { 0, body_y + 40 + i * ROW_H, side - 1, ROW_H };
            if (r.y + r.h > body_y + body_h) break;
            int active = !strcmp(cwd, places[i].path);
            int over = ui_inside(a, r);
            kit_row_bg(g, r, active, over, 0);
            ui_icon(g, K.icons, places[i].icon, (ui_rect){ 12, r.y, 24, ROW_H }, active ? K.accent : K.dim);
            kit_label(g, K.body, (ui_rect){ 44, r.y, side - 52, ROW_H }, 0, K.text, places[i].label);
            if (over && a->mouse_pressed) { emuru_strlcpy(pending_go, places[i].path, sizeof(pending_go)); }
        }
    }
    /* ---- list ---- */
    float lx = side, lw = w - side;
    float size_w = 104, type_w = show_type ? 120 : 0;
    ui_fill(g, lx, body_y, lw, HEADER_H, K.bg);
    draw_sort_header(g, (ui_rect){ lx + 40, body_y, lw - 40 - size_w - type_w - SCROLL_W, HEADER_H }, "Name", 0, 0);
    if (show_type) draw_sort_header(g, (ui_rect){ lx + lw - SCROLL_W - size_w - type_w, body_y, type_w, HEADER_H }, "Type", 1, 0);
    draw_sort_header(g, (ui_rect){ lx + lw - SCROLL_W - size_w, body_y, size_w, HEADER_H }, "Size", 2, 2);
    ui_fill(g, lx, body_y + HEADER_H - 1, lw, 1, K.border);
    float top = body_y + HEADER_H, view = body_h - HEADER_H, content = count * (float)ROW_H;
    if (want_scroll_selected && selected >= 0) {
        float y0 = selected * (float)ROW_H;
        if (y0 < scroll_y) scroll_y = y0;
        if (y0 + ROW_H > scroll_y + view) scroll_y = y0 + ROW_H - view;
        want_scroll_selected = 0;
    }
    scroll_y = kit_clampf(scroll_y, 0, kit_maxf(0, content - view));
    ui_clip_push(g, lx, top, lw - SCROLL_W, view);
    if (!count) {
        ui_icon(g, ui_font_get("icons", 32), ICON_FOLDER_OPEN, (ui_rect){ lx, top + 40, lw - SCROLL_W, 40 }, K.faint);
        ui_text_box(g, K.body, (ui_rect){ lx, top + 84, lw - SCROLL_W, 24 }, 1, K.dim, "This folder is empty");
        ui_text_box(g, K.small, (ui_rect){ lx, top + 108, lw - SCROLL_W, 20 }, 1, K.faint, "Use New folder to create one");
    }
    int clicked_row = 0;
    for (int i = 0; i < count; ++i) {
        ui_rect r = { lx, top + i * (float)ROW_H - scroll_y, lw - SCROLL_W, ROW_H };
        if (r.y + ROW_H < top) continue;
        if (r.y > top + view) break;
        int over = ui_inside(a, r) && a->mouse_y >= top && a->mouse_y < top + view;
        if (over && a->mouse_pressed) {
            static int last_row = -1;
            if ((a->double_click && i == last_row) || a->single_click) pending_open = i;
            last_row = i;
            selected = i;
            clicked_row = 1;
        }
        kit_row_bg(g, r, selected == i, over, 0);
        const item *it = &items[i];
        uint32_t icon = it->dir ? ICON_FOLDER : ICON_DOCUMENT, color = it->dir ? K.warn : K.dim;
        int handler = it->dir ? -1 : desk_app_for(it->name, apps, app_count);
        /* A file whose extension an app declared wears that app's icon. */
        if (handler >= 0 && ext_of(it->name)[0] && desk_list_has(apps[handler].opens, ext_of(it->name))) {
            icon = apps[handler].icon;
            color = apps[handler].color | 0xff000000u;
        } else if (!it->dir && (!strncmp(cwd, "/system/bin", 11) || !strncmp(cwd, "/system/apps", 12))) { icon = ICON_APPS; color = K.ok; }
        ui_icon(g, K.icons, icon, (ui_rect){ r.x + 8, r.y, 24, ROW_H }, color);
        kit_label(g, K.body, (ui_rect){ r.x + 40, r.y, r.w - 40 - size_w - type_w - 8, ROW_H }, 0, K.text, it->name);
        {
            char full[300];
            join(full, sizeof(full), it->name);
            if (guarded(full, 0, 0)) {
                float nw = ui_text_width(K.body, it->name);
                ui_icon(g, ui_font_get("icons", 14), ICON_LOCK, (ui_rect){ r.x + 46 + nw, r.y, 18, ROW_H }, K.warn);
            }
        }
        if (show_type) {
            char t[32];
            type_label(it, t, sizeof(t));
            kit_label(g, K.small, (ui_rect){ r.x + r.w - size_w - type_w + 8, r.y, type_w - 8, ROW_H }, 0, K.dim, t);
        }
        if (!it->dir) {
            char sz[24];
            kit_human_size(it->size, sz, sizeof(sz));
            ui_text_box(g, K.small, (ui_rect){ r.x + r.w - size_w, r.y, size_w - 8, ROW_H }, 2, K.dim, sz);
        }
    }
    if (a->mouse_pressed && !clicked_row && a->mouse_x > lx && a->mouse_x < lx + lw - SCROLL_W && a->mouse_y >= top &&
        a->mouse_y < top + view && !modal)
        selected = -1;                           /* click on empty space clears the selection */
    ui_clip_pop(g);
    kit_scrollbar(a, g, 20, (ui_rect){ w - SCROLL_W, top, SCROLL_W, view }, &scroll_y, content, view);
    /* ---- status bar ---- */
    ui_fill(g, 0, h - STATUS_H, w, STATUS_H, K.panel);
    ui_fill(g, 0, h - STATUS_H, w, 1, K.border);
    char sb[200];
    if (status[0]) snprintf(sb, sizeof(sb), "%s", status);
    else if (selected >= 0 && selected < count) {
        char sz[24] = "";
        if (!items[selected].dir) kit_human_size(items[selected].size, sz, sizeof(sz));
        snprintf(sb, sizeof(sb), "%s%s%s  \xc2\xb7  %d of %d", items[selected].name, sz[0] ? "  \xc2\xb7  " : "", sz, selected + 1, count);
    } else snprintf(sb, sizeof(sb), "%d item%s", count, count == 1 ? "" : "s");
    kit_label(g, K.small, (ui_rect){ 12, h - STATUS_H, w - 24, STATUS_H }, 0, K.dim, sb);
    if (modal) kit_input_restore(a, saved);

    /* ---- dialogs ---- */
    if (dialog == 1) {
        ui_rect m = kit_modal(a, g, 400, 184);
        ui_text(g, K.bold, m.x + KIT_PAD, m.y + KIT_PAD, K.text, "New folder");
        kit_field(a, g, 30, (ui_rect){ m.x + KIT_PAD, m.y + 56, m.w - 2 * KIT_PAD, KIT_ROW }, new_name, sizeof(new_name),
                  "Folder name", 1);
        if (dialog_error[0]) ui_text_box(g, K.small, (ui_rect){ m.x + KIT_PAD, m.y + 92, m.w - 2 * KIT_PAD, 20 }, 0, K.danger, dialog_error);
        float yb = m.y + m.h - KIT_PAD - KIT_ROW, xr = m.x + m.w - KIT_PAD;
        if (kit_button(a, g, 32, (ui_rect){ xr - 96, yb, 96, KIT_ROW }, "Cancel", KIT_BUTTON)) dialog = 0;
        if (kit_button(a, g, 31, (ui_rect){ xr - 200, yb, 96, KIT_ROW }, "Create", KIT_PRIMARY)) create_folder();
    } else if (dialog == 2 && selected >= 0) {
        ui_rect m = kit_modal(a, g, 420, 160);
        char q[200];
        snprintf(q, sizeof(q), "Delete \"%s\"?", items[selected].name);
        kit_label(g, K.bold, (ui_rect){ m.x + KIT_PAD, m.y + KIT_PAD, m.w - 2 * KIT_PAD, 24 }, 0, K.text, q);
        ui_text(g, K.small, m.x + KIT_PAD, m.y + 52, K.dim, "This cannot be undone.");
        float yb = m.y + m.h - KIT_PAD - KIT_ROW, xr = m.x + m.w - KIT_PAD;
        if (kit_button(a, g, 34, (ui_rect){ xr - 96, yb, 96, KIT_ROW }, "Cancel", KIT_BUTTON)) dialog = 0;
        if (kit_button(a, g, 33, (ui_rect){ xr - 200, yb, 96, KIT_ROW }, "Delete", KIT_PRIMARY)) { dialog = 0; delete_selected(); }
    } else if (dialog == 2) dialog = 0;

    /* Navigation is applied after drawing so a frame never sees a half-swapped listing. */
    /* Open first: opening a folder queues a navigation, applied right here
     * (not on some later frame that may never come without more input). */
    if (pending_open >= 0) { int i = pending_open; pending_open = -1; if (i < count) open_entry(i); }
    if (pending_go[0]) {
        char p[160];
        emuru_strlcpy(p, pending_go, sizeof(p));
        pending_go[0] = 0;
        go(p);
        ui_app_redraw(a);
    }
    a->redraw_interval_us = (dialog == 1 || editing_path) ? 265000 : (status[0] ? 1000000 : 0);
}

int main(int argc, char **argv) {
    if (ui_app_init(&app, "Files", 960, 600, 320, 240, EMURU_WINDOW_RESIZABLE)) return 1;
    kit_init();
    app_count = desk_apps_load(apps, DESK_MAX_APPS);
    emuru_strlcpy(cwd, ui_home(), sizeof(cwd));
    if (argc > 1 && argv[1][0] == '/') emuru_strlcpy(cwd, argv[1], sizeof(cwd));
    refresh();
    app.draw = draw;
    app.event = event;
    ui_app_run(&app);
    return 0;
}
