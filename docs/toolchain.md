# Emuru native toolchain plan

`libemuru` is the first native userspace ABI layer.  It is statically linked,
freestanding, and capability-aware: stdout/stderr use the process's explicit
pipe capability (or its console fallback), stdin uses its explicit input pipe,
and process termination is an explicit kernel call.  No global file descriptor
table or ambient authority is introduced.

The initial surface includes CRT startup (`main(argc, argv)`), fixed-width C
types, strings and memory operations, bounded formatting, `write`/`read`, and
a 256 KiB per-process bump heap.  `free` is deliberately a no-op and `realloc`
returns `ENOSYS`; this is a documented bootstrap allocator, not a claim of
full POSIX compatibility.

## Upstream Clang integration

Embedding real Clang means shipping upstream LLVM/Clang binaries and their
resource directory, not a command alias or a small parser.  It is gated on
these kernel/runtime interfaces:

1. A pageable userspace heap with `mmap`/`munmap`-class virtual-memory calls.
2. Capability-backed file handles with seek, metadata, directory iteration,
   and read-only path resolution for compiler inputs/resources.
3. A conventional per-process descriptor table built from explicit capability
   leases, plus pipes for compiler diagnostics and child tools.
4. Stable argv/environment delivery, process spawning/waiting, and a `/system/sdk`
   read-only SDK mount containing headers, CRT objects, and Clang resources.
5. An `x86_64-unknown-emuru` LLVM target definition, static `clang` driver,
   `clang -cc1`, `ld.lld`, and compiler-rt built against this libc.

The target is deliberately static-first: `clang hello.c -o hello` produces an
ELF with Emuru CRT startup and explicitly leased capabilities.  Dynamic linking,
POSIX emulation, and a package manager are later layers, not prerequisites for
safe native compilation.
