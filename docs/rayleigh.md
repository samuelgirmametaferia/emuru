# Rayleigh — Emuru's explicit GPU API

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

## Backends
* **VirGL (GPU)** — the kernel validates a command buffer (ownership of every
  handle, bounds of every range) and translates it into Gallium command
  streams that the host GPU executes (QEMU `virtio-gpu-gl`). One shared host
  context is used; objects stay namespaced per process and are destroyed at
  process death.
* **Software** — NOT YET IMPLEMENTED: submits return ENOSYS and boot falls back
  to the text shell on machines without a VirGL device. The API surface is the
  same; the CPU rasteriser is the remaining work item (`rayleigh/soft.rs`).

## Efficiency notes
* UI geometry is batched by (pipeline, texture) and streamed inline in one
  submission per frame; rounded rectangles and shadows are SDF quads.
* Window contents are GPU render targets sampled directly by the compositor —
  no pixel copies. Content images are over-allocated so resizes reuse them.
* Un-fenced submits; one fenced no-op per presented frame paces the compositor.
* `rayleigh perf/3s` serial lines report per-operation cost.

## Verified (this tree)
KVM + `virtio-gpu-gl` on Linux: desktop compositing ~115 fps, Harvard crest at
58 fps with 4x supersampling and reflection (host: Intel UHD 620).
