# The kernel: objects, scheduler, memory

## Objects and handles

Everything the kernel manages is an object of a fixed type: a task, a pipe, a window surface, a TCP connection. Objects of one type sit in an arena (`kernel/src/objects/slab.rs`), and a 64-bit handle names a slot in it:

| Bits | |
|---|---|
| 63..40 | generation (24 bits) |
| 39..24 | type (16 bits) |
| 23..0 | index in the arena (24 bits) |

Looking an object up is an index, a generation check and a type check. Freeing a slot raises its generation, so every old handle to it stops working. `TypedHandle<T>` makes the type part of the Rust type, so most mix-ups do not compile.

Two arenas exist: `ObjectArena`, and `ChunkedObjectArena`, which grows by whole chunks so its objects never move. Tasks use the second because interrupt entry keeps pointers to their saved registers.

Type numbers are in `kernel/src/objects/`, next to each type.

## Capabilities

A handle says which object. A capability says who may do what to it, and it is what programs hold: a token for a slot in their own capability space, never a kernel address.

A call states the operation, the rights it needs and the caller. The kernel checks the slot's generation, holder, context, rights and object type, and the authority's epoch. That touches two cache lines and takes no lock. Raising the epoch revokes every capability issued under it at once.

Who gets a capability in the first place is decided by [ark](ark.md). The code is `kernel/src/objects/authority.rs`.

## Scheduler

Each processor has its own run queue: 256 priorities, a list for each, and a bitmap to find the first that is not empty. Lower numbers run first. 0 to 127 is the real-time band and 128 to 255 is best effort, where user programs run.

- **Preemption.** The local APIC timer ticks at 1 kHz. If another thread is waiting, the running one gives way every fifth tick.
- **Waking.** A thread returns to the processor it last ran on, unless that one is busy and another is idle. A wake for another processor goes into its mailbox (64 entries, no allocation) followed by an interrupt. A full mailbox falls back to taking the other queue's lock, so no wake is lost.
- **Idle processors** are handed waiting threads from the timer, and otherwise do deferred work: composition, presentation, network, the serial log.
- **Dispatch** does not take the task arena's lock. It finds tasks through a table of stable pointers, and anything that frees a task first waits for dispatchers to leave.
- **Address spaces** get a PCID where the processor has them, so a switch keeps cached translations. An unmapping interrupts only the processors running that address space, and returns once they have all answered.

Three more pieces are written and tested, but only the boot suite uses them so far: CPU budgets (`SchedContextObject`, so much time in each period), a mutex with priority inheritance, and an EEVDF executor for kernel futures.

How it is measured: [performance.md](performance.md).

## Memory

- **Frames** come from a buddy allocator (`memory/pmm.rs`), 4 KiB to 512 GiB. Free blocks hold their own list links. It rejects a double free.
- **The kernel heap** takes sizes up to 1 KiB from six slab caches (32 to 1024 bytes) and everything else straight from the buddy allocator.
- **All physical memory** is mapped once in the upper half, from `0xffff800000000000`, with the largest pages that fit. Four-level paging leaves 128 TiB for that map. Boot stops if the machine has more; five-level paging is not written.
- **Shared memory** (`SharedMemoryObject`) is the way to share without copying: camera frames, window images. It is never executable, and is recorded as a few large extents rather than page by page.
- **User pointers** are never followed directly. The whole range is checked against the process's page tables first, then copied through the kernel's own map.

The user-space heap is `libc/src/malloc.c`, and [can be replaced](userspace.md#compiling-c-on-emuru).
