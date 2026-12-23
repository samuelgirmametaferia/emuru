#!/usr/bin/env python3
"""Extends system/manifest.json with built apps, fonts and desktop assets."""
import json
import os
import sys

root, out = sys.argv[1], sys.argv[2]
default_rice = sys.argv[3] if len(sys.argv) > 3 else "future"
with open(os.path.join(root, "system/manifest.json")) as handle:
    manifest = json.load(handle)
entries = manifest["entries"]
existing = {entry["path"] for entry in entries}

def add_dir(path, owner=None):
    # Everything under /home belongs to the user: a system-owned directory
    # there would make its contents read-only (settings could not be saved).
    if owner is None:
        owner = "user" if path.startswith("/home/") else "system"
    if path not in existing:
        entries.append({"type": "directory", "path": path, "owner": owner})
        existing.add(path)

def add_file(path, source, executable=False, owner="system"):
    if path in existing:
        return
    entry = {"type": "file", "path": path, "source": source, "owner": owner}
    if executable:
        entry["executable"] = True
    entries.append(entry)
    existing.add(path)

for directory in ("/system/apps", "/system/fonts", "/system/assets", "/system/models", "/home/system/Documents",
                  "/home/system/Pictures", "/home/system/Videos"):
    add_dir(directory)
apps_dir = os.path.join(root, "build/apps")
for name in sorted(os.listdir(apps_dir)):
    if name.endswith(".elf"):
        app = name[:-4]
        target = "/system/desktop" if app == "desktop" else f"/system/apps/{app}"
        add_file(target, f"build/apps/{name}", executable=True)
# Apps declare themselves (name, icon, colour, grants) in user/apps/<name>.app;
# every rice reads /system/apps/*.app through desk.h.
for name in sorted(os.listdir(os.path.join(root, "user/apps"))):
    if name.endswith(".app") and os.path.exists(os.path.join(apps_dir, name[:-4] + ".elf")):
        add_file(f"/system/apps/{name}", f"user/apps/{name}")
# Command-line tools (one ELF per command) plus the first-process programs.
bin_dir = os.path.join(root, "build/bin")
SPECIAL = {"init": "/system/init", "console": "/system/console"}
ALIASES = {"xxd": "hexdump", "neofetch": "fetch", "ll": None}
for name in sorted(os.listdir(bin_dir)) if os.path.isdir(bin_dir) else []:
    if not name.endswith(".elf"):
        continue
    tool = name[:-4]
    add_file(SPECIAL.get(tool, f"/system/bin/{tool}"), f"build/bin/{name}", executable=True)
for alias, target in ALIASES.items():
    if target and os.path.exists(os.path.join(bin_dir, target + ".elf")):
        add_file(f"/system/bin/{alias}", f"build/bin/{target}.elf", executable=True)
for name in sorted(os.listdir(os.path.join(root, "build/media"))) if os.path.isdir(os.path.join(root, "build/media")) else []:
    if name.endswith(".emv"):
        add_file(f"/home/system/Videos/{name}", f"build/media/{name}", owner="user")
# On-device C toolchain: TinyCC's runtime and headers plus libc for linking.
def add_tree(prefix, directory):
    full = os.path.join(root, directory)
    if not os.path.isdir(full):
        return
    add_dir(prefix)
    for name in sorted(os.listdir(full)):
        if os.path.isdir(os.path.join(full, name)):
            add_tree(f"{prefix}/{name}", f"{directory}/{name}")
        else:
            add_file(f"{prefix}/{name}", f"{directory}/{name}")
if os.path.isfile(os.path.join(root, "build/bin/tcc.elf")):
    add_dir("/system/lib")
    add_file("/system/lib/crt0.o", "build/toolchain/lib/crt0.o")
    add_file("/system/lib/libc.a", "build/toolchain/lib/libc.a")
    add_dir("/system/lib/tcc")
    add_file("/system/lib/tcc/libtcc1.a", "build/toolchain/lib/tcc/libtcc1.a")
    add_tree("/system/lib/tcc/include", "ports/tinycc/include")
    add_tree("/system/include", "libc/include")
rices_root = os.path.join(root, "build/rices")
available = sorted(os.listdir(rices_root)) if os.path.isdir(rices_root) else []
if default_rice not in available and available:
    default_rice = available[0]
add_dir("/system/rices")
add_dir("/system/rice")
for rice in available:
    base = f"/system/rices/{rice}"
    add_dir(base)
    add_dir(base + "/assets")
    src = f"build/rices/{rice}"
    add_file(f"{base}/desktop", f"{src}/desktop.elf", executable=True)
    add_file(f"{base}/theme.ini", f"{src}/theme.ini")
    add_file(f"{base}/rice.ini", f"{src}/rice.ini")
    assets = os.path.join(root, src, "assets")
    for name in sorted(os.listdir(assets)):
        if os.path.isfile(os.path.join(assets, name)):
            add_file(f"{base}/assets/{name}", f"{src}/assets/{name}")
    if rice == default_rice:
        add_file("/system/desktop", f"{src}/desktop.elf", executable=True)
os.makedirs(os.path.join(root, "build/rice"), exist_ok=True)
with open(os.path.join(root, "build/rice/default"), "w") as handle:
    handle.write(default_rice + "\n")
add_file("/system/rice/default", "build/rice/default")
print(f"default rice: {default_rice} (available: {', '.join(available)})")
add_dir("/home/system/.config")
# Shared scripts and data (selftest.sh, ...).
add_dir("/system/share")
share = os.path.join(root, "system/share")
# The shell self-test ships only in test builds (x.sh build -t).
selftest = os.environ.get("EMURU_SELFTEST") == "1"
for name in sorted(os.listdir(share)) if os.path.isdir(share) else []:
    if name == "selftest.sh" and not selftest:
        continue
    add_file(f"/system/share/{name}", f"system/share/{name}")
for directory, prefix in (("build/sdf", "/system/fonts"), ("build/assets", "/system/assets"),
                          ("build/models", "/system/models")):
    full = os.path.join(root, directory)
    if not os.path.isdir(full):
        continue
    for name in sorted(os.listdir(full)):
        if name.endswith((".sdf", ".img", ".mesh")):
            add_file(f"{prefix}/{name}", f"{directory}/{name}")
for name, text in (("welcome.txt", "Welcome to Emuru!\n\nThis note lives in ObjectFS at /home/system/Documents/welcome.txt.\nEdit it, press Ctrl+S, and it is saved through a capability-checked file object.\n"),
                   ("todo.txt", "- Open Harvard from the Start menu\n- Spin the crest with the mouse\n- Try the terminal: ls, cat, ps, neofetch\n")):
    path = os.path.join(root, "build/home", name)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as handle:
        handle.write(text)
    add_file(f"/home/system/Documents/{name}", f"build/home/{name}", owner="user")
add_dir("/home/system/agents")
add_dir("/home/system/agents/work")
for name in sorted(os.listdir(os.path.join(root, "data/agents"))):
    add_file(f"/home/system/agents/{name}", f"data/agents/{name}", owner="user")
add_file("/home/system/Documents/allocator.c", "data/allocator.c", owner="user")
with open(out, "w") as handle:
    json.dump(manifest, handle, indent=2)
print(f"manifest: {len(entries)} entries")
