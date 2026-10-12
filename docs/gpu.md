# Emuru GPU control architecture

## Implemented foundation

Emuru now has a hardware-independent GPU object model. The kernel ABI names
resources rather than vendor packets, so replacing the software adapter with a
VirtIO or native backend does not change application ownership or submission
semantics.

The implemented object types are:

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

## Authority model

Ordinary process creation grants console output only. Display access is not an
ambient process property. The trusted ring-3 system shell/compositor explicitly
acquires the one display lease and receives `DISPLAY_SUBMIT_RIGHT` for the exact
process context.

Closing the lease capability clears the holder and advances the authority
epoch. Stale copies therefore fail even after another compositor acquires the
output. The shell smoke test releases its lease before the persistent shell is
started.

Applications now receive `SurfaceObject` capabilities, not display leases.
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

## Ring-3 surface ABI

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

## Submission ABI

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

Descriptor validation is deliberately separate from authorization. The broker
will next perform constant-time capability type, generation, rights, and
context checks before queue state is touched. Shader compilation, allocation,
object discovery, and implicit synchronization are forbidden in the submit
path.

## Zero-copy memory

`SharedMemoryObject` provides page-aligned, non-executable backing with explicit
permissions and pageable or pinned residency. Physical storage is represented
as buddy extents rather than one metadata record per page. A large aligned
model buffer can therefore use a handful of records rather than millions.

Address spaces map the same physical extents at caller-selected virtual
addresses. Mapping is collision-checked in full before page-table mutation,
partial failures roll back leaf entries, and address-space teardown releases
the shared mapping count. A lifecycle fault leaks backing rather than freeing
memory that may still be mapped.

## Backend path

1. **Software adapter (implemented):** bounded display-list validation,
   software backbuffer, damage merging, and firmware scan-out.
2. **VirtIO-GPU resource presentation (implemented):** modern PCI negotiation,
   IOMMU-isolated DMA, MSI-X delivery, fence IDs, resource lifecycle, scanout
   binding, damage transfers, flushes, and safe firmware fallback.
3. **VirGL 2D composition (implemented):** validated display primitives,
   resident palette texture, batched GPU BLITs, completion fences, and a
permanent ordered software fallback.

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

## Verification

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
