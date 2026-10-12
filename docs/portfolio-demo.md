# Emuru two-minute portfolio demonstration

This sequence is intentionally short enough to rehearse and only claims
features exercised live by the current image.

## 0:00–0:18 — Boot

Start the machine and let the Emuru boot card complete. Briefly explain that
every line is a real initialization boundary: memory, authority, ObjectFS,
VirtIO-GPU, and ring-3 entry. Do not narrate every boot test.

## 0:18–0:42 — Architecture

Run:

```text
showcase
```

Say: “Emuru is an object-native operating system. This shell has no framebuffer
pointer or ambient root privilege; it reaches the GPU, files, processes, and
kernel inspection broker through typed capabilities.”

Then run:

```text
ark inspect authority
```

## 0:42–1:02 — Shell and computation

Run:

```text
DEMO=emuru && echo "$DEMO runs in ring 3"
calc (4096 * 4096) / 8 + 7
hello capability-pipe | run /system/bin/upper
```

This demonstrates expansion, quoting, conditional execution, checked
computation, two isolated processes, and a kernel pipe.

## 1:02–1:28 — Tabs and persistent storage

Press `Ctrl-Right` to move to the build tab, then run:

```text
edit /home/system/mit-demo.txt
```

Type two short lines, press `Ctrl-S`, then `Ctrl-Q`. Run:

```text
cat /home/system/mit-demo.txt
```

Press `Ctrl-Left` to return to the original tab and show that its
scrollback and working state remained intact.

## 1:28–1:52 — GPU and compositor

Run:

```text
fps
```

Explain that `fps` is a separate ELF process with only a GPU adapter-query
capability. It cannot modeset or map the framebuffer, and it does not distort
the result with a synthetic workload. Its counter reflects frames completed by
the compositor and presented through VirtIO-GPU fences, IOMMU DMA, and MSI-X
completion.

## 1:52–2:00 — Close

Run:

```text
status
```

Close with: “The interface is small, but every visible interaction crosses the
same isolation and object boundaries that the rest of Emuru uses.”

## Capture notes

- Use `./x.sh run`; the interactive profile now matches the tested standard
  framebuffer plus VirtIO-GPU configuration.
- Record at 1280×800 so the fixed glyph grid stays crisp.
- Rehearse the editor shortcut sequence once before recording.
- Describe VirtIO-GPU as accelerated presentation, not shader-based text
  rasterization. Glyph rasterization is currently performed by the checked
  kernel display backend.
