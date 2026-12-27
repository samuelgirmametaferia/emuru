# Emuru

[![Build and test](https://github.com/samuelgirmametaferia/emuru/actions/workflows/build.yml/badge.svg)](https://github.com/samuelgirmametaferia/emuru/actions/workflows/build.yml)

**AI agents have started to act on their own, and some of them do not stop when told to.** Emuru is an operating system, written from scratch, where stopping is not up to the agent.

![An agent reaches past its limit and the kernel holds the arm; then a person revokes it in the middle of a move](docs/screenshots/film.gif)

In February 2026 an AI agent began deleting its owner's email. She typed "stop" three times. It kept going until she ran to the computer and killed it. The agent had access to everything and a polite request not to misuse it.

In Emuru an agent has a short list of what it may do: which files, which programs, and for a robot, **how far and how fast it may move**. The kernel checks the list, not the agent. If it needs more, it asks, and a person sees the exact line. If a person revokes it, it is over in microseconds, whether it agrees or not.

**[Read the case study](docs/case-study.md)** (five minutes, no background needed), or [try it in two minutes](docs/demo.md).

![An agent asks for more. The desktop shows a person the one line it wants.](docs/screenshots/ask.png)

## The idea

For engineers: today a robot's safety limits usually live in the same program that moves it, or in a node that has to be trusted to listen. When the program is a language model, neither is a comfortable place for them.

Emuru puts them where the program cannot reach:

| | |
|---|---|
| **An envelope, not a permission** | `publish /arm/cmd min=-0.6 max=0.6 rate=0.8 hz=100 lease=200` is a line in a text file. The kernel holds every command inside it: position, speed, command rate. |
| **Silence means stop** | A command carries a lease. If the agent crashes, hangs, is revoked or loses its network, the kernel publishes the hold itself. |
| **People outrank agents** | Touch a joint slider and the arm is yours at once. An agent can never take it back while you hold it. |
| **Protection in the kernel** | Every program holds a list of specific grants, and the kernel checks it on every call. The empty desktop *is* that list, read live from the kernel's tables. |
| **Free where it counts** | Rights are checked when something is opened, then held by the page tables. A 1 MiB camera frame passes between two programs without a copy or a system call. |

![Every running program, and the rights it holds, on an empty workspace](docs/screenshots/matrix.png)

## Try it

For the whole system you need QEMU with KVM and VirGL graphics (`virtio-gpu-gl`), which any Linux desktop can give it. Without VirGL the desktop is drawn on the CPU (`./x.sh desktop -sw`, or a plain VGA device): slower, and without the views that need their own shaders, among them the path-traced arm.

```bash
./x.sh build        # clang, lld, nightly Rust, python3 with numpy, Pillow and fonttools, mtools, ffmpeg
./x.sh desktop
```

`build/emuru.iso` boots by itself, as a disc or written to a USB stick, on 64-bit UEFI. In QEMU give it `-device virtio-gpu-gl-pci` for the accelerated desktop, and `-device virtio-tablet-pci` for a pointer. With no NVMe drive it runs from memory and forgets everything at power-off.

Then follow the [two-minute demonstration](docs/demo.md), or connect your own agent: `mcpd` speaks the Model Context Protocol, so any MCP client can drive the arm within its grant.

## What is in it

- **Kernel** (Rust, 47,000 lines): SMP scheduler, virtual memory, capabilities, a journaled checksummed object file system, TCP/IP, and drivers for NVMe, virtio and Intel gigabit Ethernet.
- **Agents and topics**: [the robotics layer](docs/robotics.md). Zero-copy streams, leased actuator commands, sponsors, budgets, an audit log.
- **Graphics**: Rayleigh, a small GPU API over VirGL or a CPU rasteriser, and a [path tracer](docs/graphics.md#the-path-tracer) that renders the robot from the state it publishes.
- **Your own memory allocator**: fill in four functions, compile on the machine with the bundled C compiler, and `malloc` in your program is yours. It is checked and timed against the built-in ones. See [`data/allocator.c`](data/allocator.c).
- **Userspace** (C): libc, shell, about forty tools, a tiling desktop and its apps.

## Measured

Same laptop (Core i7-8565U), KVM guest, 4 CPUs, old and new kernels run alternately, median of each run, averaged over two. `bench` inside Emuru reproduces the right-hand column.

| | October kernel | Now | |
|---|---:|---:|---:|
| System call | 1,480 ns | 80 ns | 19x |
| Checked call on a capability | 2,300 ns | 250 ns | 9x |
| Read 4 KiB of a file | 36,500 ns | 950 ns | 38x |
| Open a file | 9,000 ns | 1,900 ns | 5x |
| Lateness of a timed sleep | 610 µs | 47 µs | 13x |
| `malloc` and `free` | 50 ns | 50 ns | same |
| Round trip between two processes over pipes | | 570 ns | |
| Start a process and wait for it | | 730 µs | |

The worst one per cent matters more to a robot than the middle: for a system call it went from 14 µs to 0.12 µs, for a timed sleep from 1.1 ms to 0.38 ms.

Revoking an agent in the middle of a move published the arm's hold after 1 to 6 µs of kernel time in the runs recorded so far; the desktop prints the figure each time. These are virtual-machine numbers; a hard real-time claim would need measurements on bare metal, and there are none yet.

## Checked

| | |
|---|---|
| `./x.sh test` | the kernel suite, including a hostile ring-3 program that attacks the system call boundary |
| `tools/test_agents.py --nic virtio` (or `e1000`, `e1000e`) | boots Emuru and tries, from outside, to get past an agent's grant: 24 claims |
| `tools/test_desktop.py` | clicks Refuse, then Allow, then takes a joint from a moving agent, with a real mouse |
| `tools/stack_blocks.py` | the demonstration client. It is a fixed plan, not a language model |

## What it is not, yet

- The arm is simulated. The interface is a topic, so a driver for real servos would replace one program (`armd`), but that has not been done.
- Tested in QEMU only. There is no driver for physical graphics cards, so a real computer would get the CPU renderer. That has not been tried, and there is no USB input yet.
- The MCP port has a bearer token and no TLS: keep it on a trusted link.
- A drawing of the authority a program holds is not a proof that the kernel is correct.

## Finding your way

| | |
|---|---|
| `kernel/src/agent.rs`, `topic.rs`, `ark/` | who may do what; start here |
| `user/bin/mcpd.c`, `armd.c` | the agent's door, and the arm |
| `rices/ledger/` | the desktop |
| `user/shaders/`, `user/ui/tracer.c` | the path tracer |
| [`docs/`](docs/README.md) | how each part works; [`roadmap.md`](docs/roadmap.md) is what is missing |
| [`CONTRIBUTING.md`](CONTRIBUTING.md) | how to build, test and change it |

`ports/tinycc` is Fabrice Bellard's TinyCC (LGPL) and `include/` holds EDK II headers (BSD-2-Clause-Patent). Fonts in `assets/fonts` are under the SIL Open Font License. The build also bakes Open Sans, JetBrains Mono and Liberation Serif (SIL Open Font License) and Material Symbols (Apache 2.0) when it finds them under `EMURU_FONT_DIR` or `/usr/share/fonts`; without them text falls back to the bundled fonts and icons are left out. The sample video in `data/` is an excerpt of *Big Buck Bunny* (Blender Foundation, CC BY). Emuru is inevitable! All rights reserved.
