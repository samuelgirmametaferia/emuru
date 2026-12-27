# Userspace

Emuru boots a supervising first process and runs ordinary ELF64 programs
(built against libemuru, its C library) as independent scheduled processes.
This is the native object model, not a POSIX emulation layer.

## Runtime graph

```text
/system/init (pid 1 with a GPU; /system/console without one)
  |-- holds the root of authority: files, launcher, GPU, input, ark (+ trace read)
  |
  +-- /system/rices/<rice>/desktop      files, launcher, GPU, input, ark
        +-- /system/apps/terminal       + trace read (handed down, never minted)
              +-- /system/bin/sh        the one shell (also under the console)
                    +-- /system/bin/ls, grep, ...   files only
                    +-- /system/bin/trace           + ark with trace read
                    +-- /system/apps/<gui app>      files, GPU, input, launcher, ark
```

Each arrow is a spawn that delegates an explicit subset of the parent's
capabilities. A right can be passed down or dropped, never created. Every
process has a private address space, a fixed-capacity capability space, a
stable principal, a parent (its containment), and a task-owned privileged
stack. ELF segments get their declared permissions, and writable-executable
segments are rejected. The bootstrap page (`AppBootstrap`, version 2) carries
only the issued capabilities plus an `ext` block with the argument string and
the parent's environment (`PWD`, `PATH`, exported variables), which the C
runtime turns into `argv`/`environ`.

## Syscall contract

All service calls use the same explicit register contract:

```text
rax = syscall number
rdi = capability token
rsi = exact operation
rdx = exact required right
r10 = user buffer or request address
r8  = exact buffer/request length
r9  = authenticated principal
```

The kernel does not infer an operation, object type, rights, buffer size, or
principal. User ranges are validated page-by-page with the requested direction
before any copy. Capability use is a lock-free slot/epoch check after the
current process and address space have been briefly pinned; the global process
arenas are not held across policy checks, copies, ObjectFS work, or IPC.

## Process and resource lifetime

`spawn` loads an executable from `/system/bin` (tools), `/system/apps` (GUI
programs) or `/system/rices/<name>/desktop`. It creates the process objects,
enqueues the main task, and returns three things to the parent: the child's
pid, the read end of its stdout pipe, and a **process-control capability**
naming exactly that child. `wait` parks the caller without polling. Exit or
a contained fault records the result. `reap` is separate and explicit: it
returns the child's pages, page tables, kernel stack, FPU state and slots. It
waits, briefly, until no CPU is still returning through the dead thread's
stack.

Termination is never ambient. A parent ends a child with its process-control
capability (shell `Ctrl-C`, `kill %1`). Anything else goes through the ark
broker, whose rule is given under [Authority](#authority) below. When a process dies, its children are re-parented
to pid 1, which reaps them, and its pipe endpoints close, so readers see
end-of-stream at once.

Capability close advances the per-slot generation immediately. Pipe endpoints
are reference counted, and transferring one moves read authority, never the
parent's transfer right.

## The shell and tools

Emuru has exactly one shell, `/system/bin/sh`, and one tool set, `/system/bin/*`.
Every place you can type a command runs this same program, just as every
Linux terminal runs the same bash:

| Host                 | What it is                                             |
|----------------------|--------------------------------------------------------|
| Terminal app         | GPU-rendered VT100/ANSI emulator (`/system/apps/terminal`) |
| Text console         | `/system/console`, pid 1 when there is no GPU compositor |
| Scripts              | `sh script.sh args...`, `sh -c 'command'`              |

The host talks to the shell through two pipes carrying plain terminal bytes
(keys in, ANSI text out), like a pty. The shell edits the line itself
(history, Tab completion, Ctrl shortcuts) and every external command is a
separate ring-3 process.

### Authority

There is no root and no uid. A process can do exactly what its capabilities
allow, and the shell hands each child the least it needs:

| Child                                   | Capabilities granted                  |
|-----------------------------------------|---------------------------------------|
| file tools (`ls`, `grep`, ...)          | files (read, write user objects)      |
| `sh`, `xargs`, `env`, `time`            | files, launcher, ark                  |
| `ark`, `ps`, `top`, `capabilities`      | files, ark broker                     |
| GUI programs in `/system/apps`, `fps`, `media` | files, GPU, input, launcher, ark |

Objects under `/system` are read-only for everyone. `capabilities` and
`id --json` show what the current process holds.

Job control also uses capabilities. Spawning a process returns a
**process-control capability** naming exactly that child, so `Ctrl-C` and
`kill %1` terminate through it. To end anything else, `kill PID` asks the
**ark broker**, whose `proc.terminate` policy approves:
- your own session's processes;
- anything except pid 1, when the owner is elevated.

Identity and elevation are shell builtins because they read passwords or change
this shell's own session:
- `ark setup NAME`
- `login NAME` / `su NAME`
- `ark elevate [SECONDS]`
- `ark drop`
- `ark passwd`
- `ark user add NAME`

Commands started from an elevated shell inherit its lease. See [ark.md](ark.md).

### Language

```sh
ls -l /system/bin | grep sh | wc -l      # pipelines (up to 12 stages)
echo hi > f; echo more >> f; sort < f    # redirection; 2>&1 accepted
make && echo ok || echo failed           # && || ;
top &                                    # background jobs: jobs, fg, wait, kill %N
name=world; echo "hello $name"           # variables; export, unset, set
echo ${HOME} ${X:-default} $? $$ $#      # parameter expansion
echo $(uname -s) $((6 * 7))              # command substitution, arithmetic
ls /system/b*  ls ~/Documents/*.txt      # globbing (* ? [...])
if [ -d /data ]; then echo yes; elif ...; else ...; fi
for f in *.txt; do wc -l $f; done
while read line; do echo $line; done < f
alias ll='ls -l'                         # aliases; type, which
```

Builtins: `cd export unset set exit history alias unalias type which test [
true false : read kill jobs fg wait source . break continue shift return
clear help`.

Keys: Tab completes commands and paths. Up and Down walk the history, which
is kept in `~/.sh_history`. Ctrl-A/E/K/U/W/L edit the line, Ctrl-C stops
the foreground job and Ctrl-D exits. While a command runs, typed lines go to
its standard input; Ctrl-D ends that input.

### Tools

Files: `ls cat cp mv rm mkdir rmdir touch stat tree find du df file realpath
basename dirname pwd`.
Text: `grep sed head tail wc sort uniq cut tr tee rev tac nl seq echo printf
diff hexdump xxd xargs yes`.
System: `ps top kill(builtin) free uptime uname hostname whoami id date sleep
time env lscpu lspci fetch neofetch capabilities`.

Emuru:
- `ark`: authority (see [ark.md](ark.md)).
- `desk`: wallpaper, widgets, cursor, workspaces and click behaviour, live in every rice. `desk wallpaper galaxy` and `desk wallpaper aurora` choose the two live wallpapers drawn by the GPU; `desk wallpapers` lists the rest.
- `screenshot [--open]`: saves the screen to `~/Pictures/screenshot-*.ppm` (and opens it in Photos). Programs cannot read the screen themselves: only the desktop owns the display, so the command leaves a request the desktop answers. Print Screen (or Super+Shift+S) does the same, never while the screen is locked.
- `notify TITLE [BODY]`: shows a notification on the desktop (every rice shows it as a toast; several in a row queue). Apps post the same way with `ui_notify()`; Clock uses it when a timer ends. Example: `fsck && notify fsck clean`.
- `app`: the app registry (`app`, `app info NAME`, `app open NAME`). Apps declare the file types they open in their manifest (`opens=ppm`); `app for PATH` names the app for a file and `app file PATH` opens it there, with the grants that app declares. Files uses the same lookup.
- `rice`: list and switch desktops.
- `gpu`: Rayleigh device and live rates.
- `fsck`: verifies every block.
- `defrag`: needs elevation.
- `power off|reboot`.
- `selftest`: 57 checks over the shell and tools.
Demos: `hello upper crash fps media libc-demo`.

Each tool takes `--help`. Tools that report state accept `--json` (`ls`, `stat`,
`df`, `ps`, `free`, `uptime`, `id`, `date`, `lscpu`, `lspci`, `fetch`), so
programs can parse the output. `grep` and
`sed` share a POSIX ERE/BRE engine with back-references and `\b \d \w \s`.

### Boot roles

- With a display, pid 1 is `/system/init`, whether Rayleigh draws on a VirGL
  GPU or on the CPU. It starts the chosen desktop
  (`/system/rices/<name>/desktop`), restarts it if it crashes, falls back to
  the default rice after repeated crashes, reaps orphaned applications, and
  performs rice switches. A desktop only writes its request to
  `/home/system/.rice`, and init replaces the whole session.
- When `t` is pressed at boot, or there is no display, pid 1 is
  `/system/console`, which runs `sh` and restarts it whenever it exits.

## Apps

Every app declares itself in `/system/apps/NAME.app`: its name, icon, colour, the rights it needs (`grants=`) and the file types it opens (`opens=`). Each rice, Files, Settings and the `app` command read the same manifests; an app is started with what it declares and nothing more (a launcher can hand on only rights it holds itself). This table is generated from the manifests.

| App | Command | What it does | Declared rights | Opens |
|---|---|---|---|---|
| 3D Studio | `studio` | Inspect 3D models on the GPU | files-read | mesh |
| Authority | `authority` | See who can do what: principals, guards, audit | files-read,launcher,ark | - |
| Calculator | `calc` | Calculator with history | files-write | - |
| Calendar | `calendar` | Your month at a glance, with events and reminders | files-write | - |
| Clock | `clock` | The time, a stopwatch with laps, and a countdown timer | files-write | - |
| Edit | `edit` | Text editor with find and replace | files-write | txt,md,c,h,rs,py,sh,ini,json,app,log,toml,csv,conf,* |
| Files | `files` | Browse, open, lock and unlock files | files-write,launcher,ark | - |
| Galaxy | `galaxy` | 75,000 stars and clouds orbiting on the GPU, one draw call | files-read | - |
| Hardware | `hardware` | CPUs, memory, PCI devices and storage | files-read | - |
| Harvard | `harvard` | Harvard Yard in 3D | files-read | - |
| Notes | `notes` | Quick notes saved to your Documents | files-write | - |
| Paint | `paint` | Draw with brushes and shapes | files-write | - |
| Photos | `photos` | View pictures and set your wallpaper | files-write | ppm,img |
| Scope | `scope` | Live kernel latency and trace scope | files-read,ark,trace | - |
| Settings | `settings` | Appearance, widgets, input, users and security | files-write,ark | - |
| Task Manager | `tasks` | Processes, sessions, End task, performance | files-read,ark | - |
| Terminal | `terminal` | The one shell, sh, in a GPU terminal | files-write,launcher,ark,trace | - |
| Tiles | `tiles` | Slide and merge numbered tiles; reach 2048 | files-write | - |
| Tour | `tour` | What makes Emuru different, with live demonstrations | files-write,launcher,ark | - |
| Video | `video` | Play Emuru video files | files-read | emv |

## Verification

The boot suite covers invalid pointers, forbidden mappings, stale tokens, wrong
object types (including pipe and file boundaries), malformed display work,
10,000-call flooding, interrupt return, and crash containment. The same image
passes on 1, 2, and 4 virtual CPUs. An interactive lifecycle stress run launched
and reaped 70 children (the shell has 64 capability slots), then contained another crash and completed ObjectFS
redirection/readback.

## Not supported

There is no general thread create/join, no signals (termination is the only
control operation), no dynamic linking, and no POSIX compatibility layer. The
shell's stdin forwarding is line-based (cooked), so full-screen programs that
need raw keys inside the shell are not supported yet.

## Compiling C on Emuru

`tcc` is TinyCC, from `ports/tinycc`. It finds the headers in `/system/include` and links against `/system/lib/crt0.o` and `/system/lib/libc.a`, all from the same `libc/` the system is built with:

```sh
tcc hello.c -o hello
./hello
```

Everything is statically linked. `malloc` is in `libc/src/malloc.c`; [`emuru/alloc.h`](../libc/include/emuru/alloc.h) replaces it in one program with your own.
