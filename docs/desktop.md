# The desktop

Boot goes straight to **Ledger** (`rices/ledger/desktop.c`), a tiling window manager and compositor in one program.

An empty workspace is a table: every running program, and which kinds of authority it holds, read twice a second from the kernel's capability tables. Beside it are the agents and the last things the kernel refused. Each title bar carries the same facts as a mode string:

```text
r-xa-nmg-     read, write, start programs, ark, trace, network, topics, gpu, input
```

There is one rule about colour. Everything is ink on paper; red means refused, limited or revoked.

| | |
|---|---|
| Super | launch: type a name, Enter |
| Super+Enter | terminal |
| Super+1…9 | workspace |
| Super+T | tile or float a window |
| Super+Q | close |
| Super+L | lock |
| Ctrl+Shift+F12 | text console |

Desktops are replaceable programs ([rices.md](rices.md)). `EMURU_EXTRAS=1 ./x.sh build` adds the earlier ones, their wallpapers and a few showpiece apps.

`tools/emuru_vm.py --gl --headless --script "serial rice=ledger;shot out.png"` drives the desktop for tests and takes every picture in these pages.
