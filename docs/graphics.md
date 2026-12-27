# Graphics

From the top: programs draw with **Rayleigh**; the arm is drawn by a **path tracer** built on it; underneath are the kernel's **GPU objects** and the **2D display path** that the console and fallback use.

## Rayleigh, the GPU API

Rayleigh is shaped like Vulkan/Direct3D 12: create objects up front, record
command buffers in your own memory, submit. Nothing is implicit.

| Concept            | Rayleigh                                                   |
|--------------------|------------------------------------------------------------|
| Device query       | `rl_query`, `rl_statistics`                                |
| Images / buffers   | `rl_image_create`, `rl_buffer_create` (CPU-mappable)       |
| Shaders            | built-ins (2D, SDF, texture, mask, lit mesh) or TGSI text  |
| Pipelines          | immutable: shaders + vertex layout + blend/depth/cull      |
| Command buffers    | `rl_cmd_*` recorded in userspace, `rl_submit`              |
| Display            | `rl_display_acquire` / `rl_display_present` (compositor)   |

Header: `libc/include/rayleigh.h`. Kernel: `kernel/src/rayleigh/`. Syscall 12.

### Backends
* **VirGL (GPU)** — the kernel validates a command buffer (ownership of every
  handle, bounds of every range) and translates it into Gallium command
  streams that the host GPU executes (QEMU `virtio-gpu-gl`). One shared host
  context is used; objects stay namespaced per process and are destroyed at
  process death.
* **Software** — used when there is no VirGL device: the kernel rasterises the
  same command buffers on the CPU (`rayleigh/soft.rs`). The desktop and its
  apps run. Only the built-in shaders do; creating a TGSI shader returns
  ENOSYS, so Workcell's 3D view, Galaxy and the live wallpapers are not drawn.

### The software backend
* A submission is validated and turned into a list of primitives (`record.rs`),
  which are then drawn in 32x32 tiles (`frame.rs`).
* A tile of a cleared target is skipped when its primitives, and the texels
  they sample, are what they were last time. Of the tiles that changed, only
  the pixels that differ from the screen are written to video memory, with
  16-byte stores.
* 2D drawing uses integer and fixed-point loops (`raster.rs`), with short paths
  for opaque fills, upright rounded rectangles and images drawn at their own
  size. The lit mesh shaders use floating point for every pixel (`mesh.rs`).
* It runs on one processor at a time, inside the submit call, without SIMD.
* Without a virtio GPU the loader picks a mode of at most 1280x800. Press `h`
  while it starts to keep up to 1920x1080, or `t` for the text console instead
  of the desktop (tapping the key repeatedly is the reliable way).

### Efficiency notes
* UI geometry is batched by (pipeline, texture) and streamed inline in one
  submission per frame; rounded rectangles and shadows are SDF quads.
* Window contents are GPU render targets sampled directly by the compositor —
  no pixel copies. Content images are over-allocated so resizes reuse them.
* Un-fenced submits; one fenced no-op per presented frame paces the compositor.
* `rayleigh perf/3s` serial lines report per-operation cost.

### Verified (this tree)
KVM + `virtio-gpu-gl` on Linux: desktop compositing ~115 fps, Harvard crest at
58 fps with 4x supersampling and reflection (host: Intel UHD 620).

Software backend: QEMU's emulated CPU (TCG, no hardware virtualisation) on an
Apple silicon Mac, standard VGA, 2 CPUs, 1280x800, medians:

| | Drawing | Copying to the screen |
|---|---:|---:|
| Whole screen changes (workspace switch) | 10 to 17 ms | 4 ms |
| Pointer moves | 1 ms | 0.1 ms |
| A typed character (terminal, then desktop) | 3 ms + 1 ms | 0.1 ms |

An idle desktop submits twice a second for its clock and load figures and
redraws a few tiles at most. Power-on to desktop takes about 5 s.

## The path tracer

Workcell draws the arm by tracing light. The scene is built each frame from the state `armd` publishes, so what you see is what the robot reports, not an animation.

Emuru's GPU API runs vertex and fragment shaders only, with no compute, so every step is a full-screen pass (`user/shaders/`):

1. **surface**: the first hit of each pixel: position, normal, material.
2. **path**: one light path per traced pixel, with a sample of the light at each bounce. Under load only a third to three quarters of the pixels are traced in a frame.
3. **reuse**: the previous frame's light, found by reprojecting each point through the old camera and the old pose of the part it is on. When nothing moves, samples accumulate.
4. **filter**: an edge-aware blur steered by normals, depth and variance.
5. **show**: colour, exposure, and the red wedge of the agent's envelope on the floor.

`tools/shaderc` compiles the GLSL on the development machine and bakes the TGSI text VirGL takes. On an Intel UHD 620, through a virtual machine, a frame takes 20 to 50 ms at up to a megapixel.

Submitting work to the GPU returns at once. A program sleeps only if it asks for the GPU again before it has finished, so drawing leaves the processors to the control loop.

## GPU objects in the kernel

The kernel's GPU objects are hardware-independent. The ABI names
resources rather than vendor packets, so replacing the software adapter with a
VirtIO or native backend does not change application ownership or submission
semantics.

The object types are:

- `GpuAdapterObject`: backend kind, engine mask, limits, and reset generation.
- `GpuContextObject`: principal ownership and an atomic resident-memory budget.
- `GpuBufferObject`: explicit byte size, alignment, usage, and memory domain.
- `GpuImageObject`: checked buffer view with dimensions, stride, and format.
- `GpuQueueObject`: bounded queue with monotonic submission/completion values.
- `GpuPipelineObject`: immutable compiled graphics or compute state identity.
- `GpuSubmissionPlanObject`: immutable resource and synchronization limits.
- `GpuTimelineObject`: monotonic synchronization primitive.
- `SurfaceObject`: double- or triple-buffered application-owned presentation
  surface with generation-tagged image acquisition and ordered completion.
- `DisplayOutputObject`: adapter output, mode, refresh, and format.
- `DisplayLeaseObject`: exclusive compositor authority over one output.

The UEFI framebuffer is registered as a software GPU adapter supporting
graphics, transfer, and presentation. It remains the recovery backend when no
accelerated driver matches.

Surface images follow an explicit lock-free lifecycle: `free`, `acquired`,
`queued`, `scanning`, then `free`. Acquisition returns an image index, typed
image handle, and nonzero generation. A recycled image rejects its previous
generation, presentation sequences must be monotonic, queued images cannot be
released by the producer, and scanning completion occurs strictly in order.
Each queued image carries one explicitly bounded damage rectangle which is
published with the sequence before the consumer can transition it to scanning.
When every image is owned or queued, acquisition returns backpressure rather
than allocating or blocking implicitly.

The build carries two hardware paths. VirtIO-GPU owns a resource-backed
scanout with fenced commands, MSI-X queue/config vectors, and an
endpoint attached to a VirtIO-IOMMU domain. Queue rings, command memory, and the
scanout backing are individually mapped into that domain; the MSI page is the
only mapped MMIO aperture. The device cannot DMA into unrelated kernel memory.

With VirGL negotiated, Emuru creates a persistent compositor context and a
resident 4096-entry RGB444 palette texture. Validated clears, panels, gradient
bands, rounded spans, strokes, cursors, and glyph-atlas runs become batched
VirGL BLIT commands into the scanout. This uses the host GPU and avoids CPU
framebuffer composition or pixel uploads. It deliberately avoids the optional
`glClearTexSubImageEXT` path, which is unavailable in UTM's macOS OpenGL
provider. SVGA II and software damage rendering remain recovery backends.

### Authority model

Ordinary process creation grants console output only. Display access is not an
ambient process property. The trusted ring-3 system shell/compositor explicitly
acquires the one display lease and receives `DISPLAY_SUBMIT_RIGHT` for the exact
process context.

Closing the lease capability clears the holder and advances the authority
epoch. Stale copies therefore fail even after another compositor acquires the
output. The shell smoke test releases its lease before the persistent shell is
started.

Applications receive `SurfaceObject` capabilities, not display leases.
The system shell receives a narrowly scoped adapter-factory grant and can create
double- or triple-buffered surfaces. Each surface capability carries
acquire/present/configure rights; focus administration is a separate right
derived only from adapter modeset authority. Closing a surface revokes the
authority epoch, unmaps every image, destroys the typed image/buffer/context
objects, restores the exposed scene, and returns pinned backing after the
address-space mapping count reaches zero.

Process spawn can explicitly request GPU-surface delegation. The launcher first
validates that the parent token names the adapter and contains the complete
create/allocate/map right set, then mints a child-local factory token. No GPU
authority is inferred from the executable name, and children without the spawn
flag receive none.

### Ring-3 surface ABI

Syscall 9 is a fixed-layout, version-1 surface control interface:

- `create`: requires the exact adapter create/allocate/map right set, explicit
  dimensions, format, and image count; returns a surface token plus fixed image
  addresses, stride, and byte size;
- `acquire`: requires acquire authority and returns image index, mapping,
  acquisition generation, last completed sequence, focus epoch, visible and
  occluded tile counts, and visible/focused/fully-occluded state;
- `present`: requires present authority and names the exact image generation,
  next sequence, and one bounded damage rectangle;
- `release`: uses a separate canonical 16-byte request so unused presentation
  fields cannot become ambiguous ABI state;
- `configure`: changes explicit placement, bounded z-order, and visibility
  against an expected focus epoch. Focus requests require the distinct focus
  administration right.

Surface backing is RW/NX in ring 3. The syscall never accepts the pixels as a
pointer for presentation: the compositor resolves the capability-owned shared
object and copies only validated damage from physical backing. SMP systems wake
the existing presentation AP; uniprocessor systems consume synchronously. A
fixed 16-surface global budget, at most three 64-MiB images per surface, and
acquisition backpressure prevent implicit growth in the frame path.

### Submission ABI

`GpuSubmissionDescriptor` is a fixed 1320-byte, versioned descriptor. It has no
pointer-sized or architecture-dependent fields and explicitly carries:

- exactly one submission class: compute, graphics, or present;
- immutable plan capability and monotonically increasing sequence;
- workgroup/draw dimensions;
- up to 32 buffer or image bindings with slot, offset, length, and access;
- up to eight wait timeline points and eight signal timeline points.

Validation rejects unknown versions or flags, zero and overflowing ranges,
duplicate binding slots, duplicate signal timelines, invalid tokens, invalid
counts, and nonzero unused entries. The canonical-zero rule prevents ignored
descriptor bytes from becoming an accidental compatibility or covert-data ABI.

Descriptor validation is separate from authorization, which checks capability
type, generation, rights and context before queue state is touched. Shader compilation, allocation,
object discovery, and implicit synchronization are forbidden in the submit
path.

### Zero-copy memory

`SharedMemoryObject` provides page-aligned, non-executable backing with explicit
permissions and pageable or pinned residency. Physical storage is represented
as buddy extents rather than one metadata record per page. A large aligned
model buffer can therefore use a handful of records rather than millions.

Address spaces map the same physical extents at caller-selected virtual
addresses. Mapping is collision-checked in full before page-table mutation,
partial failures roll back leaf entries, and address-space teardown releases
the shared mapping count. A lifecycle fault leaks backing rather than freeing
memory that may still be mapped.

### Backend path

1. **Software adapter (implemented):** bounded display-list validation,
   software backbuffer, damage merging, and firmware scan-out.
2. **VirtIO-GPU resource presentation (implemented):** modern PCI negotiation,
   IOMMU-isolated DMA, MSI-X delivery, fence IDs, resource lifecycle, scanout
   binding, damage transfers, flushes, and safe firmware fallback.
3. **VirGL 2D composition (implemented):** validated display primitives,
   resident palette texture, batched GPU BLITs, completion fences, and an
   ordered software fallback.

   The terminal's animated `stars` and static `grid` backgrounds are procedural
   display-list themes lowered to these resident-palette VirGL BLIT primitives.
   The star field has bounded parallax/twinkle motion and smoothly interpolated
   aurora, rose, ice, and ember palettes. They do not yet
   constitute a general programmable fragment-shader interface. A future shader
   ABI must validate immutable programs, declare resource bounds, and enforce a
   watchdog before arbitrary ring-3 shader programs can be accepted safely.
4. **Asynchronous presentation (implemented):** a two-frame latency-bounded backpressured
   queue, AP-owned rendering, a dedicated deferred-work IPI, completion IDs,
   queue telemetry, capability-owned application surfaces, shared RW/NX image
   mappings, and a synchronous uniprocessor fallback. EDID/display events,
   hotplug, resize, timeout recovery, and device reset remain next.
5. **Compute:** validated SPIR-V subset, immutable pipeline compilation,
   explicit dispatch and barriers, watchdog, and reset containment.
6. **Native adapters:** documented Intel family first, AMD second, while the
   software adapter remains permanently available.

The virtual integration target now has real MSI-X and VirtIO-IOMMU transport.
Physical-machine isolation still requires Intel VT-d and AMD-Vi backends behind
the same fail-closed IOMMU boundary.

### Verification

The boot suite exercises:

- context memory quotas and overflow rejection;
- image bounds and stride validation;
- queue depth, ordering, completion, and backpressure;
- timeline monotonicity;
- duplicate surface-image rejection;
- valid and hostile fixed submission descriptors;
- real VirtIO 1 negotiation and output discovery against QEMU's device;
- 2D resource creation, backing attachment, scanout binding, transfer, and
  flush against QEMU's VirtIO-GPU implementation;
- a ring-3 shell frame that must advance the hardware presentation counter;
- ring-3 surface create/map/acquire/present/complete/release/close, including a
  stale acquisition rejection and a real damaged hardware frame;
- two overlapping ring-3 clients with deterministic z-order, clipping,
  full-occlusion telemetry, focus transfer, stale-focus rejection, hide/move,
  fair deferred scheduling, and teardown restoration;
- the packaged `/system/bin/fps` ELF reading capability-checked compositor
  telemetry without generating a synthetic rendering workload;
- native SVGA FIFO command and completion counters when that adapter is active;
- fence advancement, MSI-X queue delivery, and IOMMU-isolated VirtIO DMA;
- one pinned shared allocation mapped into two independent address spaces;
- exclusive display lease acquisition, close, epoch revocation, and reacquisition;
- the existing invalid pointer, stale capability, wrong object type, syscall
  flood, process fault, and SMP suites.

## The 2D display path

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

The display-list v1 primitive set is fully lowered to
VirGL when the validated compositor context is available.

### Display object and authority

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

### Version 1 wire format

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

### Loader contract

The ELF64 loader accepts bounded, statically linked x86-64 executables, validates
the program-header table, rejects writable-executable segments, and maps each
`PT_LOAD` segment with its declared permissions. The shell currently has RX
code, read-only constants, RW/NX state, a zeroed RW/NX stack, and a separate
RW/NX bootstrap page.

### Verified boundaries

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

### Multi-client composition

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

### Not done

- Compute queues
- Hotplug, resize, and reset recovery
- vector-font shaping, subpixel antialiasing, and dynamic font installation
