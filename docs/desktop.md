# The desktop

Boot goes straight to **Ledger** (`rices/ledger/desktop.c`), a tiling window manager and compositor in one program.

An empty workspace is a table: every running program, and which kinds of authority it holds, read twice a second from the kernel's capability tables. Beside it are the agents and the last things the kernel refused. Each title bar carries the same facts as a mode string:

```text
r-xa-nmg-     read, write, start programs, ark, trace, network, topics, gpu, input
```

There is one rule about colour. Everything is ink on paper; red means refused, limited or revoked.

| | |
|---|---|
| Super | launch: type a name, Enter |
| Super+Enter | terminal |
| Super+1…9 | workspace |
| Super+T | tile or float a window |
| Super+Q | close |
| Super+L | lock |
| Ctrl+Shift+F12 | text console |

Desktops are replaceable programs (see below). `EMURU_EXTRAS=1 ./x.sh build` adds the earlier ones, their wallpapers and a few showpiece apps.

`tools/emuru_vm.py --gl --headless --script "serial rice=ledger;shot out.png"` drives the desktop for tests and takes every picture in these pages.

## Rices: swappable desktops

A **rice** is a complete desktop: window manager, shell chrome and theme,
packaged as a directory. The default image ships `ledger`; the others come
with `EMURU_EXTRAS=1`:

| rice      | where                  | concept                                                 |
|-----------|------------------------|---------------------------------------------------------|
| `ledger`  | `rices/ledger/`        | default. Ink on paper, tiling; the empty workspace is the live authority table |
| `lupine`  | `rices/lupine/`        | Dark, keyboard-driven tiling: status line, workspaces, command palette, live kernel counters, halftone wolf on empty workspaces |
| `windows` | `rices/windows/` | taskbar, Start menu and desktop icons (the original Emuru UI) |
| `harbor`  | `rices/harbor/`        | light and calm: menu bar, centred dock, contour-line wallpaper |

The compositor protocol, GPU path (Rayleigh) and every app are shared; a rice
only decides how windows are placed, framed and launched.

### Anatomy

```
my-rice/
  rice.ini     name=, title=, description=, author=
  theme.ini    palette + fonts + optional colour remap
  desktop.c    the compositor/shell (compiled against libui + libemuru)
  bake.py      optional: `bake.py OUT_DIR` writes assets
```

`x.sh build` compiles every rice it finds in `rices/*/` and in
`$EMURU_RICE_PATH`, if set, to
`/system/rices/<name>/desktop`, copies `theme.ini`/`rice.ini`, and runs
`bake.py` into `/system/rices/<name>/assets/`.

`EMURU_RICE=<name>` picks the default (`/system/rice/default`, also copied to
`/system/desktop` as a fallback). Default is `ledger`.

### theme.ini

```
name=Lupine
dark=1
bg= surface= panel= text= dim= border= accent= accent_text= hover= danger= ok= warn=   (RRGGBB)
text_bias=0.02                 # SDF text weight nudge
font.ui= font.ui_bold= font.display= font.mono= font.mono_bold= font.icons=
map.FFFFFF=14171A              # remap legacy palette colours for every app
```

Apps written against the legacy light palette (`UI_WHITE`, `UI_TEXT`,
`UI_ACCENT`, ...) inherit the theme through `map.*` without changes.
Image tints are never remapped; dark-scene apps (Harvard, 3D Studio, Video)
call `ui_theme_remap(0)` to keep literal colours.

### Switching

* Settings → Personalization → Desktop rice.
* Lupine palette: "Switch rice: …".
* Any process with write access: write the name to `/home/system/.rice`.

A desktop never starts another desktop. `/system/init` (pid 1) owns the
session. It notices the request within 200 ms, ends the old desktop's whole
process tree, and starts the new rice. The desktop it started is ended with
the process-control capability; its applications are ended through the ark
broker, which approves because init contains them. Orphans are reaped. If a
rice crashes three times within a minute, init falls back to the default
rice.

### Writing a rice

Start from `rices/lupine/desktop.c` (~800 lines). The loop is:

1. `rl_display_acquire` + `emuru_compositor_claim`.
2. `emuru_compositor_list` → one `emuru_window_info` per client window
   (GPU image handle, size, flags). Place with `emuru_compositor_configure`.
3. Draw with `ui_*` into the display image, `rl_display_present`.
4. Route input from `emuru_compositor_wait_input` to the focused window with
   `emuru_compositor_post`.

### Lupine keys

| key | action |
|-----|--------|
| Super (tap) | command palette |
| Super+Enter | terminal |
| Super+1..4 / +Shift | workspace / send window |
| Super+T | tile ⇄ float |
| Super+F | zoom window |
| Super+J / K | focus next / previous |
| Super+Q, Alt+F4 | close |
