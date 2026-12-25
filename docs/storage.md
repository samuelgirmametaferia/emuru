# Storage

Emuru boots applications and assets from a generated system package and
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

## Host files and media

`data/` is the host-side import directory. Every `./x.sh build` recursively
packages its visible files and directories at the same path below `/data` in
ObjectFS. Symlinks and hidden path components are rejected or skipped, paths
are canonicalized by the package builder, and the source files are retained.
The package identity includes file contents, so a changed host file creates a
new package generation on the next boot. ObjectFS then persists ordinary edits
on the NVMe-backed system disk.

The package step uses ffmpeg to add bounded compatibility sidecars:

- PNG, JPEG, and WebP receive a non-upscaled P6 PPM sidecar;
- MP4, MOV, MKV, WebM, AVI, and M4V receive a 320x180, 10 fps, at-most-ten-second
  RGB565 `.emv` sidecar;
- P6 PPM and uncompressed 24/32-bit BMP are consumed directly.

The original file remains available at its original `/data` path. In Emuru,
`view /data/image.png` or `play /data/clip.mp4` first opens that object and then
falls back to its generated sidecar when the original codec is not native.
The repository ships `emuru-demo.mp4` and `emuru-demo.png` so a fresh build can
immediately demonstrate both paths. Attribution and the CC BY 3.0 license are
in `/data/README.txt`.

`/system/bin/media` is a separate ELF64 ring-3 process. Spawn delegation gives
it a read-only filesystem capability, an input capability, and a bounded
triple-buffered GPU surface factory. It cannot acquire the display lease,
write ObjectFS, modeset, address arbitrary kernel memory, or open a path outside
`/data`. PPM/BMP decoding and EMV RGB565 expansion currently run on the CPU;
surface presentation and composition use the existing GPU compositor. Space
pauses video and Q or Escape closes it.

EMV playback reads one complete bounded frame per userspace request; the
kernel services that request with 4 KiB checked copy chunks. This preserves the
small trusted stack buffer while avoiding dozens of ring transitions per
frame. Surface acquisition polls quit input and has a finite retry bound, and
the automated boot suite must decode, present, and cleanly exit a real packaged
video frame.

This bounded preview format is not general codec
support. Long-form streaming and hardware video decode need a mounted data
volume, asynchronous file reads, codec services, audio timing, and a dedicated
video-decode queue. Keeping that boundary explicit prevents an untrusted codec
from becoming part of the kernel or compositor.

## Not done

- ACPI MCFG/ECAM in addition to x86 PCI configuration mechanism #1.
- MSI-X and per-CPU NVMe I/O queue pairs instead of the early polling queue.
- IOMMU-backed DMA domains for the native NVMe transport on hardware that
  exposes VT-d or AMD-Vi.
- Dataset Management/deallocate and namespace hot-plug handling.
- A transaction that atomically switches the complete installed package set.

