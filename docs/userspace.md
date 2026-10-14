# Emuru Userspace v2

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
broker (`terminate <pid>`), which approves only processes inside the
caller's own containment. When a process dies, its children are re-parented
to pid 1, which reaps them, and its pipe endpoints close, so readers see
end-of-stream at once.

Capability close advances the per-slot generation immediately. Pipe endpoints
are reference counted, and transferring one moves read authority, never the
parent's transfer right.

## The shell and tools

`/system/bin/sh` serves every terminal: pipelines of up to 12 stages,
`< > >> 2>&1`, `&& || ; &`, quoting, `$VAR ${VAR:-x} $(cmd) $((expr))`,
globbing, `if/for/while`, aliases, history and Tab completion. About 65 tools
cover files, text and system inspection, and state-reporting tools offer
`--json` for agents. See [shell.md](shell.md).

## Verification

The boot suite covers invalid pointers, forbidden mappings, stale tokens, wrong
object types (including pipe and file boundaries), malformed display work,
10,000-call flooding, interrupt return, and crash containment. The same image
passes on 1, 2, and 4 virtual CPUs. An interactive lifecycle stress run launched
and reaped 70 children—more than the shell's complete 64-slot capability
capacity—then successfully contained another crash and completed ObjectFS
redirection/readback.

## Honest boundary

There is no general thread create/join, no signals (termination is the only
control operation), no dynamic linking, and no POSIX compatibility layer. The
shell's stdin forwarding is line-based (cooked), so full-screen programs that
need raw keys inside the shell are not supported yet.
