# Emuru desktop

> The desktop is a **rice** (see [rices.md](rices.md)). The default, **Lupine**,
> is a tiling desktop with a status line, workspaces and a command palette; the
> Windows-style desktop lives in the `windows-rice` repo.

Boot starts `/system/init`, which runs the chosen rice (the text console `/system/console` runs instead when no
Rayleigh backend exists). The desktop owns the display; applications own
windows.

* **Compositor/WM** (`user/apps/desktop.c`) — Windows 10 look: taskbar, Start
  menu with tiles and search, desktop icons, toasts, caption buttons, drag to
  move, resize from any edge/corner, double-click-title maximise, snap to
  screen edge, Alt+Tab, Alt+F4, Win+D/E/↑/↓, cursor shapes.
* **Window protocol** (syscall 13, `libc/include/emuru/window.h`) — an app
  creates a window, renders into a Rayleigh image, attaches it, presents, and
  receives key/pointer/wheel/resize/close/focus events. Only the compositor
  can list windows or inject events.
* **Input** — PS/2 and virtio-input (absolute tablet = real mouse). Events are
  evdev-coded with kernel-tracked modifiers.
* **UI toolkit** — `user/ui/` (libui): GPU 2D renderer, glyph atlases baked
  from Open Sans / JetBrains Mono / Material Symbols, immediate-mode widgets.

## Apps (`user/apps/`)
Harvard (3D crest, 4x SSAA, orbit/zoom) · Terminal (VT100/ANSI emulator running `/system/bin/sh`: VT colours,
history, completion, pipes, redirection, real processes) · Notes · File
Explorer · 3D Studio · Video · Calculator · Task Manager · Paint · Settings.

## Running on Linux
```
./x.sh build            # needs clang, lld, nightly Rust, python3, mtools
./x.sh desktop          # GTK window, KVM, VirGL host GPU
./x.sh desktop -sw      # virtio-gpu without 3D
tools/emuru_vm.py --gl --headless --script "wait 8; shot out.png; ..."
```
`emuru_vm.py` drives keyboard/mouse over QMP and captures real frames, which
is how every screenshot in `shots/` was produced.

## libc
`libc/` is an ISO C library plus Emuru's object API (`emuru/object.h`): files,
namespaces, pipes and processes are typed capability objects, not POSIX file
descriptors. `FILE*` streams wrap those objects.

## Bare-metal tools

* **Hardware** (`user/apps/hardware.c`): CPU identity (CPUID), TSC clock,
  memory, GPU path and the full PCI inventory via `emuru_system_cpu/pci`.
* **Scope** (`user/apps/scope.c`): per-CPU kernel trace rings
  (`emuru_system_trace`) as a timeline with event counts.

## Boot

While the system package is installed the kernel animates a running wolf
(`tools/bake_wolf.py` → `kernel/assets/wolf.txt`, drawn by `kernel/src/splash.rs`).
Text everywhere is GPU signed-distance-field text (`tools/bake_sdf.py`).
