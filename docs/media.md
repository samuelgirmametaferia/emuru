# Host data and the Emuru media application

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
recorded in `/data/MEDIA-CREDITS.txt`.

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

This bounded preview format is intentionally not a claim of general codec
support. Long-form streaming and hardware video decode need a mounted data
volume, asynchronous file reads, codec services, audio timing, and a dedicated
video-decode queue. Keeping that boundary explicit prevents an untrusted codec
from becoming part of the kernel or compositor.
