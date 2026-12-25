#!/usr/bin/env python3
"""Scriptable Emuru VM driver for Linux hosts.

Boots build/emuru.img under QEMU (KVM when available, VirGL host-GPU
acceleration when requested) with a QMP control socket, then runs a small
script of actions so a human or an agent can drive the desktop without a
physical keyboard/mouse and capture real frames:

    tools/emuru_vm.py --gl --script "wait 8; shot boot.png; key ctrl-alt-t;
                       wait 2; type ls; key ret; move 400 300; click; shot t.png"

Actions (separated by ';'):
    wait SECONDS            sleep
    shot FILE.png           QMP screendump (PNG)
    key COMBO               e.g. ret, a, shift-a, ctrl-c, alt-f4
    type TEXT               types printable ASCII as key presses
    move X Y                absolute pointer move (virtio-tablet coordinates
                            are scaled from the 1920x1080 desktop)
    click [left|right]      press+release a button at the current position
    down / up [button]      press or release (drag)
    drag X1 Y1 X2 Y2        press at (X1,Y1), move in steps, release at (X2,Y2)
    scroll N                wheel (+ up / - down)
    serial PATTERN [SECS]   wait until the serial log contains PATTERN
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import struct
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WIDTH, HEIGHT = 1920, 1080

KEYMAP = {
    " ": "spc", "\n": "ret", "-": "minus", "=": "equal", "/": "slash",
    ".": "dot", ",": "comma", ";": "semicolon", "'": "apostrophe",
    "[": "bracket_left", "]": "bracket_right", "\\": "backslash",
    "`": "grave_accent", "\t": "tab",
}
SHIFTED = {
    "!": "1", "@": "2", "#": "3", "$": "4", "%": "5", "^": "6", "&": "7",
    "*": "8", "(": "9", ")": "0", "_": "minus", "+": "equal", "?": "slash",
    ">": "dot", "<": "comma", ":": "semicolon", '"': "apostrophe",
    "{": "bracket_left", "}": "bracket_right", "|": "backslash", "~": "grave_accent",
}


class Qmp:
    def __init__(self, path, timeout=30.0):
        deadline = time.time() + timeout
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.1)
        self.file = self.sock.makefile("rwb")
        self._read()
        self.cmd("qmp_capabilities")

    def _read(self):
        while True:
            line = self.file.readline()
            if not line:
                raise RuntimeError("QMP closed")
            message = json.loads(line)
            if "event" in message:
                continue
            return message

    def cmd(self, name, **arguments):
        payload = {"execute": name}
        if arguments:
            payload["arguments"] = arguments
        self.file.write((json.dumps(payload) + "\n").encode())
        self.file.flush()
        reply = self._read()
        if "error" in reply:
            raise RuntimeError(f"{name}: {reply['error']}")
        return reply.get("return")

    def hmp(self, line):
        return self.cmd("human-monitor-command", **{"command-line": line})


def write_png(path, width, height, rgb_rows):
    raw = b"".join(b"\x00" + row for row in rgb_rows)
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)
    with open(path, "wb") as handle:
        handle.write(b"\x89PNG\r\n\x1a\n")
        handle.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        handle.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        handle.write(chunk(b"IEND", b""))


def vnc_capture(path, sock_path):
    """Minimal RFB 3.8 client: one raw full-frame update saved as PNG.

    QEMU cannot screendump a GL (VirGL texture) scanout, but egl-headless
    reads the texture back for its VNC server, so VNC sees real GPU output."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(20)
    sock.connect(sock_path)
    def recv(count):
        data = b""
        while len(data) < count:
            part = sock.recv(count - len(data))
            if not part:
                raise RuntimeError("vnc closed")
            data += part
        return data
    recv(12)
    sock.sendall(b"RFB 003.008\n")
    types = recv(recv(1)[0])
    if 1 not in types:
        raise RuntimeError("vnc requires auth")
    sock.sendall(b"\x01")
    if struct.unpack(">I", recv(4))[0] != 0:
        raise RuntimeError("vnc security failed")
    sock.sendall(b"\x01")
    width, height = struct.unpack(">HH", recv(4))
    recv(16)
    recv(struct.unpack(">I", recv(4))[0])
    # 32bpp little-endian, true colour, r<<16 g<<8 b
    sock.sendall(struct.pack(">BxxxBBBBHHHBBBxxx", 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0))
    sock.sendall(struct.pack(">BxH", 2, 1) + struct.pack(">i", 0))
    sock.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, width, height))
    frame = bytearray(width * height * 4)
    covered = 0
    while covered < width * height:
        kind = recv(1)[0]
        if kind != 0:
            if kind == 2:
                continue
            if kind == 3:
                recv(3); recv(struct.unpack(">I", recv(4))[0]); continue
            recv(5 if kind == 1 else 0)
            continue
        recv(1)
        count = struct.unpack(">H", recv(2))[0]
        for _ in range(count):
            x, y, w, h, enc = struct.unpack(">HHHHi", recv(12))
            if enc != 0:
                raise RuntimeError(f"unexpected encoding {enc}")
            data = recv(w * h * 4)
            for row in range(h):
                start = ((y + row) * width + x) * 4
                frame[start:start + w * 4] = data[row * w * 4:(row + 1) * w * 4]
            covered += w * h
    sock.close()
    rows = []
    for row in range(height):
        line = frame[row * width * 4:(row + 1) * width * 4]
        rgb = bytearray(width * 3)
        rgb[0::3] = line[2::4]
        rgb[1::3] = line[1::4]
        rgb[2::3] = line[0::4]
        rows.append(bytes(rgb))
    write_png(path, width, height, rows)


class Vm:
    def __init__(self, args):
        self.args = args
        self.tmp = tempfile.mkdtemp(prefix="emuru-vm-")
        self.qmp_path = os.path.join(self.tmp, "qmp.sock")
        self.vnc_path = os.path.join(self.tmp, "vnc.sock")
        self.serial_path = args.serial or os.path.join(self.tmp, "serial.log")
        vars_copy = os.path.join(self.tmp, "vars.fd")
        shutil.copy(os.path.join(ROOT, "firmware/edk2-vars.fd"), vars_copy)
        gpu = "virtio-gpu-gl-pci" if args.gl else "virtio-gpu-pci"
        if args.gl:
            display = "egl-headless" if args.headless else f"{args.display},gl=on"
        else:
            display = "none" if args.headless else args.display
        accel = ["-accel", "kvm", "-cpu", "host"] if (os.access("/dev/kvm", os.W_OK) and not args.tcg) \
            else ["-accel", "tcg", "-cpu", "max"]
        self.command = [
            "qemu-system-x86_64", "-machine", "q35", *accel,
            "-m", args.memory, "-smp", str(args.cpus),
            "-vga", "none",
            "-drive", f"if=pflash,format=raw,readonly=on,file={os.path.join(ROOT, 'firmware/edk2-code.fd')}",
            "-drive", f"if=pflash,format=raw,file={vars_copy}",
            *self.boot_media(getattr(args, "iso", None)),
            "-device", f"{gpu},id=gpu0,edid=on,xres={WIDTH},yres={HEIGHT}",
            "-device", "virtio-tablet-pci",
            "-device", "virtio-keyboard-pci",
            "-display", display,
            # QEMU user networking: guest 10.0.2.15, host reachable at 10.0.2.2.
            "-netdev", "user,id=net0" + "".join(
                f",hostfwd=tcp:127.0.0.1:{pair.split(':')[0]}-:{pair.split(':')[1]}" for pair in args.forward),
            "-device", {"virtio": "virtio-net-pci,netdev=net0,disable-legacy=on"}.get(args.nic, f"{args.nic},netdev=net0"),
            "-serial", f"file:{self.serial_path}",
            "-qmp", f"unix:{self.qmp_path},server=on,wait=off",
            "-no-reboot",
        ]
        if args.headless or not args.gl:
            # Screenshots read the GPU scanout through egl-headless's VNC
            # server; a GL GTK window cannot be combined with VNC.
            self.command[-1:-1] = ["-vnc", f"unix:{self.vnc_path}"]
        if args.iommu:
            self.command[self.command.index(f"{gpu},id=gpu0,edid=on,xres={WIDTH},yres={HEIGHT}")] += ",iommu_platform=on"
            self.command[-1:-1] = ["-device", "virtio-iommu-pci,boot-bypass=on,granule=4k"]
        self.stderr = open(os.path.join(self.tmp, "qemu.stderr"), "w")
        self.process = subprocess.Popen(self.command, stdout=self.stderr, stderr=self.stderr)
        self.qmp = Qmp(self.qmp_path)
        self.x, self.y = WIDTH // 2, HEIGHT // 2

    @staticmethod
    def boot_media(iso):
        """The build's own disks, or only the ISO, as a stranger would run it."""
        image = os.path.join(ROOT, "build/emuru.iso")
        if iso == "disc":
            return ["-drive", f"media=cdrom,format=raw,readonly=on,file={image}"]
        if iso == "usb":
            return ["-drive", f"if=none,format=raw,id=stick,file={image},snapshot=on",
                    "-device", "qemu-xhci", "-device", "usb-storage,drive=stick"]
        return ["-drive", f"format=raw,file={os.path.join(ROOT, 'build/emuru.img')},snapshot=on",
                "-drive", f"if=none,format=raw,id=emuru-nvme,file={os.path.join(ROOT, 'build/emuru-system.img')},snapshot=on",
                "-device", "nvme,drive=emuru-nvme,serial=EMURU0001"]

    def serial(self):
        try:
            with open(self.serial_path, "r", errors="replace") as handle:
                return handle.read()
        except OSError:
            return ""

    def wait_serial(self, pattern, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            if pattern in self.serial():
                return True
            if self.process.poll() is not None:
                return False
            time.sleep(0.2)
        return False

    def shot(self, path):
        path = os.path.abspath(path)
        vnc_capture(path, self.vnc_path)
        print(f"shot {path}")

    def key(self, combo):
        keys = [{"type": "qcode", "data": part} for part in combo.split("-")]
        events = [{"type": "key", "data": {"down": True, "key": k}} for k in keys]
        self.qmp.cmd("input-send-event", events=events)
        time.sleep(0.03)
        events = [{"type": "key", "data": {"down": False, "key": k}} for k in reversed(keys)]
        self.qmp.cmd("input-send-event", events=events)
        time.sleep(0.03)

    def type_text(self, text):
        for char in text:
            if char.isalpha() and char.isupper():
                self.key("shift-" + char.lower())
            elif char.isalnum():
                self.key(char)
            elif char in SHIFTED:
                self.key("shift-" + SHIFTED[char])
            elif char in KEYMAP:
                self.key(KEYMAP[char])

    def move(self, x, y):
        self.x, self.y = x, y
        scale = lambda value, size: int(value * 32767 / (size - 1))
        self.qmp.cmd("input-send-event", events=[
            {"type": "abs", "data": {"axis": "x", "value": scale(x, WIDTH)}},
            {"type": "abs", "data": {"axis": "y", "value": scale(y, HEIGHT)}},
        ])
        time.sleep(0.02)

    def button(self, name, down):
        self.qmp.cmd("input-send-event", events=[
            {"type": "btn", "data": {"down": down, "button": name}}])
        time.sleep(0.04)

    def scroll(self, count):
        name = "wheel-up" if count > 0 else "wheel-down"
        for _ in range(abs(count)):
            self.button(name, True)
            self.button(name, False)

    def drag(self, x1, y1, x2, y2, steps=12):
        self.move(x1, y1)
        self.button("left", True)
        for step in range(1, steps + 1):
            self.move(x1 + (x2 - x1) * step // steps, y1 + (y2 - y1) * step // steps)
            time.sleep(0.03)
        self.button("left", False)

    def close(self):
        try:
            self.qmp.cmd("quit")
        except Exception:
            pass
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()


def run_script(vm, script):
    for raw in script.split(";"):
        parts = raw.strip().split()
        if not parts:
            continue
        action, rest = parts[0], parts[1:]
        if action == "wait":
            time.sleep(float(rest[0]))
        elif action == "shot":
            vm.shot(rest[0])
        elif action == "key":
            vm.key(rest[0])
        elif action == "type":
            vm.type_text(raw.strip()[5:])
        elif action == "move":
            vm.move(int(rest[0]), int(rest[1]))
        elif action == "click":
            name = rest[0] if rest else "left"
            vm.button(name, True)
            vm.button(name, False)
        elif action == "dclick":
            for _ in range(2):
                vm.button("left", True)
                vm.button("left", False)
        elif action == "down":
            vm.button(rest[0] if rest else "left", True)
        elif action == "up":
            vm.button(rest[0] if rest else "left", False)
        elif action == "drag":
            vm.drag(*map(int, rest[:4]))
        elif action == "scroll":
            vm.scroll(int(rest[0]))
        elif action == "regs":
            dump = vm.qmp.hmp("info registers -a")
            for line in dump.splitlines():
                if line.startswith("CPU#") or "RIP=" in line or line.startswith("CS ="):
                    print(line)
        elif action == "hmp":
            print(vm.qmp.hmp(raw.strip()[4:]))
        elif action == "serial":
            seconds = float(rest[1]) if len(rest) > 1 else 30
            ok = vm.wait_serial(rest[0], seconds)
            print(f"serial {rest[0]!r}: {'found' if ok else 'TIMEOUT'}")
        else:
            raise SystemExit(f"unknown action {action}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--gl", action="store_true", help="virtio-gpu-gl (VirGL host GPU)")
    parser.add_argument("--headless", action="store_true", help="no window (egl-headless with --gl)")
    parser.add_argument("--display", default="gtk", help="gtk or sdl when not headless")
    parser.add_argument("--iommu", action="store_true", help="add virtio-iommu (slower)")
    parser.add_argument("--tcg", action="store_true", help="force software CPU emulation")
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="2G")
    parser.add_argument("--nic", default="virtio", choices=["virtio", "e1000", "e1000e"])
    parser.add_argument("--forward", action="append", default=[], metavar="HOST:GUEST",
                        help="forward 127.0.0.1:HOST to a TCP port in the guest")
    parser.add_argument("--iso", choices=["disc", "usb"], help="boot build/emuru.iso and nothing else")
    parser.add_argument("--serial", help="serial log path")
    parser.add_argument("--script", default="", help="action script")
    parser.add_argument("--keep", action="store_true", help="leave the VM running after the script")
    args = parser.parse_args()
    vm = Vm(args)
    try:
        run_script(vm, args.script)
        if args.keep:
            vm.process.wait()
    finally:
        if not args.keep:
            vm.close()
        log = vm.serial()
        tail = "\n".join(line for line in log.splitlines() if "EMURU" in line)[-6000:]
        print("--- serial (EMURU lines) ---")
        print(tail)
        with open(os.path.join(vm.tmp, "qemu.stderr")) as handle:
            err = handle.read().strip()
        if err:
            print("--- qemu stderr ---")
            print(err[-3000:])


if __name__ == "__main__":
    sys.exit(main())
