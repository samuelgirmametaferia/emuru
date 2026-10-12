# Emuru interactive system shell (`emsh`)

`emsh` is a persistent freestanding ELF64 application running entirely at ring
3. It cannot access framebuffer memory, keyboard ports, kernel memory, or the
authority database directly. Its bootstrap capabilities name the console,
display service, keyboard input stream, `ark` broker, process launcher, and
root ObjectFS namespace. Its GPU factory grant can create bounded application
surfaces but cannot modeset or access the framebuffer.

## Interactive terminal features

- In-line insertion, Backspace, Delete, Home, End, and left/right movement
- Up/down command history with 32 retained entries
- Tab completion for built-ins
- Page Up/Page Down scroll through the 96-line terminal history without moving
  the command cursor; typing returns to the live prompt
- Ctrl-A/E, Ctrl-C, Ctrl-D, Ctrl-K, Ctrl-L, and Ctrl-U editing behavior
- macOS Command-letter is translated by the kernel as the corresponding
  terminal control shortcut. Command-plus and Command-minus change text scale
  between 1×, 2×, and 3×; the physical Control key continues to work normally.
- 96-line bounded scrollback rendered through damage-tracked display lists
- A terminal-owned front/back cell grid; edits compare against the displayed
  grid instead of clearing and repainting the terminal
- Dirty cells merged into bounded 64-cell command chunks, with separate color
  runs only where text is actually visible
- A restrained Linux-terminal layout with an inline prompt and up to sixteen
  persistent workspaces. The tab bar is absent for a single workspace.
  `Ctrl-T`/`Command-T` creates and activates a workspace, Control/Command plus
  Left/Right cycles without a nine-tab shortcut ceiling, and `tab N` selects
  one directly. `tab title NAME` assigns a bounded 1–22 character title.
  Scrollback, command line, history, status, and working directory are isolated
  per tab; exported environment remains process-wide.
- Contextual output for help, status, authority, memory, CPU, storage, and
  drivers; the normal terminal starts without promotional or instructional text
- A fast left-aligned boot status stream on the Rose Pine palette. The kernel
  validation phase uses an original animated 8-bit runner instead of a progress
  bar (smoke mode skips the userspace sequence).
- Single/double quotes, backslash escaping, `$VARIABLE`, and `$?` expansion
- Local assignments, `export`, `unset`, and `env`
- Command sequencing with `;`, `&&`, and `||`
- Filesystem-backed ELF launch with explicit spawn, wait, and reap
- A bounded two-process pipeline using transferred pipe-read authority
- Truncating `>` redirection into an absolute ObjectFS path and `cat` readback
- Built-ins for status, object namespaces, storage, drivers, memory, CPUs,
  uptime, navigation, history, identity, and version information
- `edit`, `nano`, and `vi` open the same bounded modal `emedit` application.
  It reads and writes ObjectFS through capability-checked syscalls, supports
  insertion, line navigation, Home/End, Backspace/Delete, four-space tabs,
  scrolling, `Ctrl-S`/`Command-S` save, and `Ctrl-Q`/`Command-Q` close. Its buffer is deliberately
  capped at 8 KiB rather than performing hidden allocation in the input path.
- `calc` evaluates checked signed 64-bit decimal or hexadecimal arithmetic
  with parentheses, unary signs, `+`, `-`, `*`, `/`, and `%`. Overflow and
  division by zero fail explicitly.
- `showcase`/`fetch` renders a compact live architecture card designed for the
  portfolio demonstration without pretending that unimplemented subsystems
  exist. `showcase mit` adds a 15-second, key-skippable GPU display-list
  sequence that introduces Emuru's actual memory, SMP, authority, storage,
  driver, and compositor systems.
- `font regular|display|italic` selects the packaged Space Mono regular, bold,
  or italic face and `zoom +|-` changes scale. The build rasterizes the OFL
  Google Fonts sources into native 16x32, three-level antialiased kernel glyph
  atlases; display lists retain a face and scale per run, so applications can
  mix faces and sizes without magnifying an 8x16 bitmap.
- `fps` toggles a continuously refreshed, non-blocking terminal overlay.
- `shader stars [aurora|rose|ice|ember]`, `shader waves`, `shader aurora`,
  `shader auto`, `shader grid`, and `shader off` select the terminal background.
  Stars drift and twinkle at a bounded 12 Hz, while the 20x45 HSV pixel-wave
  field updates at 30 Hz with independent X/Y motion and a dark luminous
  contour. Palettes use four-second smoothstep transitions, and automatic mode
  cycles without abrupt color changes. The resulting rectangles are
  composed by VirGL on accelerated boots and by the checked backbuffer on
  recovery boots.
- `play` and `view` launch `/system/bin/media` as a separate ring-3 process.
  The child receives only a surface factory, keyboard input, and a read-only
  ObjectFS namespace; media paths are additionally confined to `/data`.
- Script-oriented built-ins include `printf` (`%s`, `%%`, and common escapes),
  `touch`, `head [-n COUNT]`, `wc`, and `test`/`[` string and file predicates.
- Portfolio-oriented but fully functional utilities include capability-backed
  `cp`, streaming `grep`, a bounded `hexdump`, executable discovery through
  `which`, and `neofetch` as an alias for the live architecture showcase.

## FPS utility

The interactive `fps` command is a toggle: the overlay remains visible and
refreshes from timer-backed input waits until `fps` is entered again. It does
not busy-loop or create a synthetic benchmark. A packaged `/system/bin/fps`
ELF remains as the permission-isolated telemetry smoke client used by the boot
suite. Both paths read the same capability-checked fixed telemetry structure;
neither receives a display lease or framebuffer mapping.

Example output: `fps: 60.0 compositor | frames 42 | target 60 Hz | 1280x800`.
The boot suite runs this exact telemetry client in both uniprocessor and SMP
configurations.

## `ark`, not `sudo`

`ark` is an authority request client. The kernel checks an explicit ArkBroker
capability, authenticated principal, operation ID, required rights, buffer, and
length on every call. It then evaluates the named operation independently.
Holding the broker capability does not turn the process into an all-powerful
principal.

Read-only inspection operations are currently approved. Reboot, shutdown,
mounting, and driver loading are deliberately denied because this shell has not
been issued their future administrative capabilities. Requests are recorded in
the serial audit stream with PID, principal, and response size.

## Deliberate compatibility boundary

Pipelines and redirection now cross real kernel object boundaries. For example,
`hello aura | run /system/bin/upper` creates two scheduled processes and
delegates a read-only pipe endpoint to the second, while
`hello aura > /home/system/aura.txt` writes through a `FileHandleObject`.
Version 1 intentionally accepts two external pipeline stages, truncating `>`
only, and absolute paths. This is a real native shell, but it is not presented
as Bash-compatible: general job control, signals, arbitrary pipeline graphs,
input redirection, globbing, command substitution, shell functions, and
subshells require additional kernel/process ABI work. Those features must be
built over process groups, signals, and waitable pipe graphs rather than
emulated inside the terminal process.

The bare-metal smoke mode runs this same ELF and exercises variable expansion,
quoted tokenization, `&&`, environment assignment, an authorized `ark` request,
the ELF loader, a bounded display-list frame, and the ring-3 surface lifecycle.
It creates two shared images, writes pixels, presents real damage, waits for
completion, releases acquired images, proves the old generation is stale, and
closes the surface. The kernel still requires queue completion plus VirtIO
fence and MSI-X advancement. Normal boot launches the image without the smoke
flag and blocks efficiently in the input syscall.

## Rendering and threading boundary

Terminal and editor rendering both use semantic front/back cell grids and
submit only changed chunks. On VirGL, Basic Display translates clears,
rectangles, gradients, rounded spans, and cached glyph-atlas runs into batched
GPU BLIT commands from a resident RGB444 palette; framebuffer pixels are not
composed or uploaded by the CPU. A checked software backbuffer remains the
recovery path when VirGL is absent. This keeps a normal keystroke
proportional to the edited cells rather than to the framebuffer, document, or
scrollback size.

The shell is currently one ring-3 task, while launched commands are independent
scheduled tasks with private address spaces and privileged stacks. Emuru does
not yet expose shared-address-space thread create/join or a completion barrier,
so ordered terminal draws remain on the shell task. The cell grid is split into
independent bounded chunks so later user threads can distribute layout work
without changing the display ABI. The display output advertises 60 Hz. On SMP,
pixel submission is serialized by an AP-owned bounded presentation queue and
completed through VirtIO-GPU transfers, fences, and MSI-X interrupts; the
ring-3 caller receives backpressure instead of rendering inside the syscall.
Text layout stays in the trusted display validator, while cached glyph runs and
all resulting pixels are composed by the host GPU on the VirGL path. The
font-face and scale fields are explicit per command; there is no implicit font
discovery in the syscall hot path.

Interactive latency is treated as a hard constraint. Ambient animation is
suspended while input is active, editor frames are produced only for actual
edits, and failed non-blocking submissions are retried without advancing the
shell's damage state. The compositor keeps at most two frames queued so visual
effects cannot accumulate ahead of keystrokes.

`perf` runs the shell's resident parser, checked calculator, and builtin
dispatcher microbenchmarks. Automated boots additionally emit machine-readable
`PERF_REPORT` records for the text-heavy `help` frame and the media player's
first-frame decode/present path. These reports are part of the normal SMP and
VirGL regression run rather than a separate synthetic graphics demo.
