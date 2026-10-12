# Emuru Userspace v1

Emuru now boots a persistent ring-3 system shell and launches ordinary ELF64
applications as independent scheduled processes. This is a vertical slice of
the native object model; it is not a POSIX emulation layer.

## Runtime graph

```text
system shell (ring 3, first production task)
  |-- ProcessLauncher capability -> spawn / wait / reap
  |-- RootNamespace capability   -> open ObjectFS node
  |-- FileHandle capabilities    -> explicit read/write offset
  |-- Pipe capabilities          -> bounded read/write endpoints
  |-- Display/Input/Console/Ark capabilities
  |
  +-- /system/bin/hello (ProcessObject + AddressSpaceObject + Task)
          stdout PipeObject
  +-- /system/bin/upper (separate process; delegated stdin read endpoint)
  +-- /system/bin/crash (fault-containment probe)
```

Every process has a private address space, a fixed-capacity capability space,
a stable principal, a parent relationship, and a task-owned 32 KiB privileged
stack. ELF segments receive their declared permissions; writable-executable
segments are rejected. A separate bootstrap page carries only explicitly issued
capabilities and arguments into the new process.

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

`spawn` loads an executable from the authorized `/system/bin` namespace,
creates its objects, and enqueues its main task. `wait` parks the calling task
without polling. Exit or a contained fault writes the result into the saved
waiter context and makes it runnable. `reap` is separate and explicit: after the
result is observed it returns the child's user pages, page tables, kernel stack,
FPU state, process slot, task slot, and IPC endpoints.

Capability close advances the per-slot generation immediately. Pipe endpoints
are reference counted; transfer requires a dedicated transfer right and grants
the recipient read-only authority, never the parent's transfer right. The pipe
buffer is reclaimed after the last reader and writer close. File handles are
also reclaimed on close. Stable authority records are intentionally retained
for now so concurrent stale-token checks never dereference freed policy memory;
epoch-based authority-record reclamation is a later memory-footprint refinement.

## Current shell-visible slice

- `hello text` or `run /system/bin/hello text` launches and waits for a child.
- `hello text | run /system/bin/upper` connects two separate processes through
  a bounded `PipeObject` and transfers only the input-read capability.
- `hello text > /home/system/result.txt` writes pipe output through a writable
  `FileHandleObject` into ObjectFS.
- `cat /home/system/result.txt` reads through a read-only file handle with
  explicit offsets.
- `run /system/bin/crash` produces a contained #UD result and leaves the shell
  alive.

Pipelines are deliberately limited to two external stages in v1, output
redirection is truncating `>` only, and paths must be absolute. These limits are
visible syntax contracts, not hidden guesses.

## Verification

The boot suite covers invalid pointers, forbidden mappings, stale tokens, wrong
object types (including pipe and file boundaries), malformed display work,
10,000-call flooding, interrupt return, and crash containment. The same image
passes on 1, 2, and 4 virtual CPUs. An interactive lifecycle stress run launched
and reaped 70 children—more than the shell's complete 64-slot capability
capacity—then successfully contained another crash and completed ObjectFS
redirection/readback.

## Honest boundary

The production ObjectFS service currently uses the real ObjectFS v2 format and
transaction paths over a bounded RAM block object. Files and executable loading
are real within a boot, but persistence across reboot requires the native block
transport to replace that RAM backend. There is not yet general thread
create/join, signals/job control, arbitrary pipeline depth, dynamic linking, or
an ABI compatibility library.
