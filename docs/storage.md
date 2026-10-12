# Emuru storage and image pipeline

Emuru now boots applications and assets from a generated system package and
uses a persistent ObjectFS partition on a real NVMe command path. Nothing in
the kernel source needs an `include_bytes!` entry when a new program, font,
image, or other system asset is added.

## Build and run

```sh
./x.sh build
./x.sh run -headless -img
```

The build produces:

- `build/system.pkg`: deterministic, checksummed objects from
  `system/manifest.json`.
- `build/emuru.img`: FAT UEFI boot medium containing the EFI program and
  `EFI/EMURU/SYSTEM.PKG`.
- `build/emuru.iso`: UEFI ISO carrying the same package.
- `build/emuru-system.img`: a 256 MiB GPT disk with an aligned Emuru ObjectFS
  partition. QEMU exposes this disk as an NVMe namespace.

Set `EMURU_SYSTEM_DISK_MIB` while building to select another system-disk size.
A build reconstructs the image. Running without rebuilding preserves ObjectFS
contents across boots.

## Adding packaged content

Add an entry to `system/manifest.json`. Sources are relative to the repository
root, while destination paths are absolute ObjectFS paths. Directory, file,
executable, and system-ownership metadata are explicit. The package builder
rejects duplicate paths, traversal, repository escapes, invalid types, and
oversized paths.

The bootloader reads the package through UEFI before exiting boot services. The
kernel validates its header, version, complete payload CRC32C, every entry CRC,
all bounds, UTF-8 paths, flags, padding, and duplicate paths before applying it.
A package ID stored inside ObjectFS makes unchanged boots allocation-free at
the package-update layer. A corrupt existing ObjectFS fails closed; it is never
silently reformatted.

System-owned package objects are reconstructed into the runtime authority map
on every mount. Ordinary file capabilities may read them but cannot overwrite
them or create children beneath protected directories. User-owned package
directories, such as `/home/system`, remain writable.

## Storage layers

```text
PCI configuration -> NVMe controller/namespace -> BlockDeviceObject
                                               -> GPT/MBR discovery
                                               -> bounded partition block object
                                               -> ObjectFS objects
```

There is no VFS switch or filesystem operations table. A partition is a
checked block-object slice that translates LBAs and can explicitly coalesce
512-byte namespace sectors into 4 KiB ObjectFS blocks. Bounds are enforced
before the parent device sees a request.

The native NVMe path performs PCI class discovery, BAR sizing, uncacheable MMIO
mapping, controller reset/readiness timeouts, physically contiguous admin and
I/O queues, Identify Controller/Namespace, PRP construction, bounded DMA bounce
buffers, read, write, flush, completion phase checking, and controller teardown.
It currently uses one polling queue so early boot does not depend on unfinished
MSI-X routing.

## Partition compatibility

The parser supports primary and backup GPT headers, GPT entry-array CRCs,
protective/hybrid MBR detection, all four MBR primary slots, and bounded EBR
chains for logical partitions. It retains every GPT type GUID and every MBR
type byte without a whitelist, so Linux, Windows, vendor, and unknown partition
types remain discoverable as block objects. Overlaps, cycles, invalid ranges,
excessive counts, and corrupt checksums fail closed.

This means all type identifiers inside GPT and MBR are supported; it does not
claim filesystem compatibility with ext4, NTFS, or other on-partition formats,
nor does it yet parse unrelated disk-label families such as Apple Partition Map
or BSD disklabels.

## Deliberate next steps

- ACPI MCFG/ECAM in addition to x86 PCI configuration mechanism #1.
- MSI-X and per-CPU NVMe I/O queue pairs instead of the early polling queue.
- IOMMU-backed DMA domains for the native NVMe transport on hardware that
  exposes VT-d or AMD-Vi.
- Dataset Management/deallocate and namespace hot-plug handling.
- A transaction that atomically switches the complete installed package set.

