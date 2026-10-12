# Emuru Basic Display vertical slice

## What exists now

Emuru boots a persistent ring-3 system-shell ELF through a permission-separated
ELF64 loader. The process has a fixed-capacity capability space containing
independently typed grants for console output, an exclusive display lease,
keyboard input, and `ark` requests. It never receives a framebuffer address.
Ordinary process creation does not grant display access.

Applications can instead use syscall 9 with an explicitly issued GPU factory
capability to create bounded `SurfaceObject` images. Those mappings are shared
RW/NX data, never framebuffer aliases. Acquire, present, release, and close are
generation checked; only the kernel compositor can consume a queued image and
touch scan-out.

The Basic Display backend validates a versioned display list and merges damage
rectangles. When VirGL is active, it lowers every current primitive—including
glyph-atlas runs—into batched GPU BLITs from a resident 4096-color RGB444
texture. The CPU performs layout and validation but does not compose or upload
framebuffer pixels. A native SVGA II backend remains
available behind strict scan-out matching, while the standard QEMU profile uses
the canonical firmware renderer because QEMU does not reliably accept the
legacy rectangle-fill command. Separate firmware-damage tracking preserves
display-list order when a verified native backend is active.
The software recovery path transfers changed regions to the VirtIO-GPU scanout.
Font bitmaps are validated once into a fixed glyph-run atlas; text rendering
fills cached contiguous spans instead of decoding and scaling every individual
font pixel on every frame.

The system shell adds a semantic backbuffer above this layer: fixed-size text
cells are composed off-screen, diffed against the previous cell frame, and
submitted in bounded dirty chunks. This prevents cursor movement and ordinary
typing from repainting the full terminal. The two stages are deliberately
separate: applications understand cells and widgets, while the kernel alone
owns pixels, validation, damage merging, and scan-out.

Unsupported future operations still rasterize through the permanent software
recovery adapter. The current display-list v1 primitive set is fully lowered to
VirGL when the validated compositor context is available.

## Display object and authority

- Scan-out metadata: `TYPE_ID_DISPLAY` (`0x0700`)
- Authorized submission object: `TYPE_ID_DISPLAY_LEASE` (`0x070b`)
- Operation: `DISPLAY_SUBMIT_OPERATION` (`1`)
- Required right: `DISPLAY_SUBMIT_RIGHT` (`bit 0`)
- Syscall: `SYSCALL_DISPLAY_SUBMIT` (`2`)
- Maximum request: 64 KiB / 256 commands

Every submission explicitly supplies the capability token, operation, required
rights, user buffer, byte length, and authenticated principal. Authorization
happens before the user buffer is interpreted. The entire byte range is checked
before copying, then the entire display list is validated before rendering, so
an invalid command cannot leave a partially applied frame.

## Version 1 wire format

The 16-byte header contains:

| Offset | Size | Meaning |
|---:|---:|---|
| 0 | 4 | `EMUI` magic |
| 4 | 2 | Version (`1`) |
| 6 | 2 | Command count |
| 8 | 4 | Total byte length |
| 12 | 4 | Frame identifier |

Each command is 40 bytes and carries its opcode, flags, signed origin, unsigned
extent, two RGB colors, payload offset/length, corner radius, scale, and an
explicit font-face byte. Version 1 supports clear, solid rectangle, vertical
gradient, rounded rectangle, rectangle stroke, and text. Text payloads must
follow the command table. Scale is per run, allowing mixed text sizes.

## Loader contract

The ELF64 loader accepts bounded, statically linked x86-64 executables, validates
the program-header table, rejects writable-executable segments, and maps each
`PT_LOAD` segment with its declared permissions. The shell currently has RX
code, read-only constants, RW/NX state, a zeroed RW/NX stack, and a separate
RW/NX bootstrap page.

## Verified boundaries

The bare-metal suite exercises valid ring-3 rendering plus malformed display
lists, wrong-typed capabilities, stale capabilities, invalid pointers, forbidden
memory, syscall flooding, timer interrupt return, and process crash containment.
When VirtIO-GPU is present, the shell smoke test requires fence advancement and
an MSI-X queue interrupt as well as a completed frame. When SVGA is present it
also requires native command and completion counters to advance.

On SMP, a validated display list is copied into an eight-frame bounded queue
and the syscall returns without rendering it. A designated AP drains that
queue from the kernel deferred-work loop and is awakened through a dedicated
non-scheduling IPI. Queue saturation is reported as `EAGAIN`; uniprocessor
systems retain a synchronous recovery path. The worker loop uses an
interrupt-disabled queue recheck before `STI; HLT`, closing the classic lost
wakeup window.

Surface presentation shares that deferred-work owner. The syscall publishes an
image generation, monotonic sequence, and damage rectangle, then returns. The
AP resolves the capability-owned shared backing, copies only the damaged rows
into a per-surface kernel cache, recomposes the clipped screen damage, presents
it through firmware/VirtIO, and marks the image reusable. Uniprocessor boot
uses the same consumer synchronously.

## Multi-client composition

Each surface has explicit signed placement, bounded z-order, visibility,
opacity, and focusability. Equal-z surfaces retain deterministic creation
order. Composition clips both screen damage and every surface boundary before
calculating source offsets, so partially off-screen clients never produce an
unchecked copy. The base display-list image and final scan-out image are
separate: removing, hiding, or moving a surface restores the exact underlying
scene rather than leaving stale pixels.

Focus changes are serialized by a monotonically advancing focus epoch. Clients
must submit the epoch they observed; stale configure requests fail. Requesting
focus additionally requires `SURFACE_RIGHT_FOCUS_ADMIN`, which is minted only
from a factory grant containing modeset authority. If a focused surface is
hidden or closed, focus deterministically moves to the topmost visible,
focusable surface.

Occlusion is recalculated only after geometry, visibility, or first-frame
changes. Exact scanline union coverage determines whether a surface is fully
hidden, while bounded 32-pixel tiles provide visible/occluded telemetry to the
client. Fully occluded surfaces retain their latest pixels and completion
semantics but do not schedule redundant scan-out work.

The deferred compositor consumes one frame at a time with a persistent
round-robin cursor over live surface handles. A client with a continuously full
queue therefore cannot starve another client. Present remains non-blocking;
per-surface image leasing and queue limits provide backpressure.

Basic Display constructs a checked glyph-run atlas from the packaged bitmap
font during initialization. Every cached row is reconstructed and compared
with its source bitmap before the display service is published. Text rendering
then fills contiguous foreground spans (and one background span for opaque
glyphs) instead of decoding and writing every source pixel independently.

## Intentionally deferred

- Signed application packages and dynamic executable loading
- 3D rasterization and compute queues
- Hotplug, resize, and reset recovery
- vector-font shaping, subpixel antialiasing, and dynamic font installation

These are kept out of the first slice so the capability, loader, and display ABI
can stabilize before they become compatibility contracts.
