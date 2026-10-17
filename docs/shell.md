# The Emuru shell and command-line tools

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

## Authority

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

## Language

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

## Tools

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
agents and robots can parse the output without screen scraping. `grep` and
`sed` share a POSIX ERE/BRE engine with back-references and `\b \d \w \s`.

## Boot roles

- With a VirGL GPU, pid 1 is `/system/init`. It starts the chosen desktop
  (`/system/rices/<name>/desktop`), restarts it if it crashes, falls back to
  the default rice after repeated crashes, reaps orphaned applications, and
  performs rice switches. A desktop only writes its request to
  `/home/system/.rice`, and init replaces the whole session.
- Without a GPU, pid 1 is `/system/console`, which runs `sh` and restarts it
  whenever it exits.
