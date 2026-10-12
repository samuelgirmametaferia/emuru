# Emuru ring-0 WASM Driver Kit

This subsystem treats WebAssembly as a checked instruction format executed by
the kernel, not as permission by itself. A driver has private fixed-size linear
memory and one import:

```text
emuru.driver.submit(request_pointer: i32) -> i32
```

`request_pointer` addresses a 48-byte little-endian descriptor inside that
driver's linear memory. No request contains a kernel virtual address.

## Request descriptor v1

| Offset | Size | Field |
|---:|---:|---|
| 0 | 2 | ABI version (`1`) |
| 2 | 2 | opcode |
| 4 | 2 | expected object type |
| 6 | 2 | reserved, must be zero |
| 8 | 4 | required operation ID |
| 12 | 4 | explicit transfer length |
| 16 | 8 | capability token |
| 24 | 8 | exact required rights |
| 32 | 8 | operation-specific address/offset |
| 40 | 8 | operation-specific value/output address |

The host checks descriptor bounds, exact operation, exact requested rights,
capability generation, subject, context, authority epoch, object type, and all
payload ranges before touching a device.

## Security invariants

- WASM memory is fixed at activation. `memory.grow`, floating point, tables,
  indirect calls, unknown imports, and unvalidated control flow are rejected.
- Every invocation has explicit fuel. Driver code never runs inside an interrupt
  handler.
- IRQ vectors 48–127 only increment a saturating per-route counter and send LAPIC
  EOI. Drivers poll the counter through an interrupt capability.
- DMA memory comes from the PMM, is physically contiguous, zeroed on allocation
  and destruction, quota charged by actual allocation size, and never mapped
  into WASM memory.
- DMA buffers explicitly transition `CPU -> device -> CPU`. CPU copies and
  release fail while a buffer is device-owned.
- IOMMU domains fail closed unless a platform backend is installed. Identity DMA
  exists only through the explicitly unsafe trusted-hardware registration API.
- IOMMU unmap and invalidation completes before a translated buffer authority is
  retired or its physical pages are reused.
- Device lifecycle is `Active`, `Quiesced`, `Faulted`, or `Removed`. Hot removal
  retires the authority atomically, making outstanding capabilities unusable.
- Driver execution releases the global registry lock. Different drivers may run
  concurrently on different CPUs; re-entry into the same instance returns busy.

## Storage-driver path

A storage driver receives capabilities selected by the kernel loader:

1. MMIO or port range for its controller.
2. Interrupt route, initially masked.
3. DMA domain with explicit maximum buffer size, total quota, and address width.
4. Console capability only when diagnostics are allowed.

The driver allocates DMA through its domain, copies commands/data from private
memory, synchronizes ownership to the device, programs only the returned bus
address, unmasks its IRQ, and polls completions. It synchronizes completed
buffers back to the CPU before copying results into private memory.

Controller adapters terminate at `BlockDeviceObject`. The object filesystem
uses only checked block requests, media generations, and durability barriers;
it never observes MMIO, IRQ, DMA, USB, or WASM implementation details. USB mass
storage, NVMe, AHCI, virtio, and RAM devices therefore share one storage ABI.

## Native bring-up adapters

The kernel now has legacy x86 PCI configuration enumeration, checked memory and
I/O BAR sizing, standard capability-list traversal, MSI-X table programming,
an NVMe controller/namespace path, VirtIO-IOMMU, VirtIO-GPU presentation, and a
VMware SVGA II 2D FIFO renderer. The software framebuffer remains active as a
recovery scanout.

These native adapters are bootstrap implementations, not an exception to the
WASM driver design. Their fixed-layout transports establish the typed kernel
broker operations that isolated control-plane modules will invoke. VirtIO-GPU
negotiates `ACCESS_PLATFORM`; its endpoint, rings, command buffer, scanout, and
MSI aperture are explicitly installed in a translated domain.

## Platform work still required

The virtual integration target has translated VirtIO-GPU DMA, MSI-X delivery,
fenced completion, native 2D commands, and a bounded AP-owned nonblocking
presentation queue. Production hardware still requires
ACPI MCFG/ECAM, IOAPIC routing, Intel VT-d and AMD-Vi backends, AHCI/USB/network
controllers, hotplug, resize, and reset recovery. Platforms without an
installed IOMMU backend remain explicitly
trusted-physical and never masquerade as isolated.
