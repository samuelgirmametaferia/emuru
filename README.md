# windows-rice

The Windows-style desktop for [Emuru](../emuru), packaged as a **rice**:
a self-contained desktop + theme that Emuru can swap at runtime.

Light palette, taskbar, Start menu with tiles, caption buttons, Aero-style
snap, open-window animations. It is the original Emuru desktop, split out so
the system default can be something else (Lupine) while this stays available.

## Use it

Build Emuru with this repo on the rice path (the default is `../windows-rice`):

    EMURU_RICE_PATH=../windows-rice ./x.sh build      # included, Lupine is default
    EMURU_RICE=windows ./x.sh build                   # make it the default rice

At runtime: Settings → Appearance → Desktop rice, or the Lupine command
palette entry "Switch rice: windows". The choice is stored in
`/home/system/.rice`; running desktops poll it and hand the display over.

## Layout

| file        | purpose                                                         |
|-------------|-----------------------------------------------------------------|
| `rice.ini`  | `name=`, `title=`, `description=`, `author=`                    |
| `theme.ini` | palette, font families, optional `map.RRGGBB=RRGGBB` remap       |
| `desktop.c` | the compositor/window manager/shell (links libui + libemuru)    |
| `bake.py`   | optional: `bake.py OUT_DIR` generates assets (wallpaper)         |

See `docs/rices.md` in the Emuru repo for the full rice standard.
