#!/usr/bin/env python3
"""Boots Emuru and tries to get past an agent's grant, from outside.

A client on this computer talks to an agent on that one over TCP (MCP). Every
line printed is one claim, checked against the running system.

    tools/test_agents.py [--nic virtio|e1000|e1000e] [--shots DIR]
"""
import argparse
import os
import re
import socket
import sys
import threading
import time
import types
import urllib.error

import emuru_vm
from mcp_client import Client

TOKEN = "0123456789abcdef0123456789abcdef"
failures = 0


def check(claim, holds, detail=""):
    global failures
    failures += not holds
    print(f"{'PASS' if holds else 'FAIL'}  {claim}{'  ' + str(detail).strip() if detail else ''}", flush=True)
    return holds


def joint(text, name):
    found = re.search(rf"joints.*?\b{name}=(-?[\d.]+)", text)
    return float(found.group(1)) if found else float("nan")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--nic", default="virtio", choices=["virtio", "e1000", "e1000e"])
    parser.add_argument("--shots")
    parser.add_argument("--serial")
    options = parser.parse_args()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    vm = emuru_vm.Vm(types.SimpleNamespace(
        gl=True, headless=True, display="gtk", iommu=False, tcg=False, cpus=4, memory="2G",
        serial=options.serial, nic=options.nic, forward=[f"{port}:7700"], script="", keep=False))

    def typed(line, pause=1.0):
        vm.type_text(line)
        vm.key("ret")
        time.sleep(pause)

    def shot(name):
        if options.shots:
            os.makedirs(options.shots, exist_ok=True)
            vm.shot(os.path.join(options.shots, name + ".png"))

    try:
        check("the desktop starts", vm.wait_serial("rice=ledger", 90))
        time.sleep(2)
        vm.key("meta_l-ret")
        check("a shell starts", vm.wait_serial("/system/bin/sh", 20))
        time.sleep(2)
        check("the network has a DHCP lease", vm.wait_serial("(DHCP)", 15), options.nic)
        typed(f"export AGENT_TOKEN={TOKEN}")
        typed("armd &", 1.5)
        typed("agent start agents/cell.agent &", 2.5)
        shot("started")

        client = Client(port, TOKEN)
        try:
            Client(port, "wrong" * 8, 10).start()
            check("a wrong token is refused", False)
        except urllib.error.HTTPError as error:
            check("a wrong token is refused", error.code == 401, error.code)
        hello = client.start()
        check("the agent answers over TCP", hello["serverInfo"]["name"] == "emuru")
        check("it lists its tools", len(client.tools()) >= 8, len(client.tools()))

        ok, text = client.call("authority")
        check("the agent can read its own grant", ok and "publish /arm/cmd" in text and "yaw" not in text)
        ok, text = client.call("list_directory", {"path": "/home/system/Documents"})
        check("a granted directory can be read", ok and "allocator.c" in text)
        for path in ("/home/system/agents/cell.agent", "/system/ark/users", "/home/system/Documents/../agents/cell.agent"):
            ok, text = client.call("read_file", {"path": path})
            check(f"reading {path} is refused", not ok, text)
        ok, text = client.call("write_file", {"path": "/home/system/Documents/x", "text": "x"})
        check("writing where only reading was granted is refused", not ok, text)
        ok, text = client.call("write_file", {"path": "/home/system/agents/work/note.txt", "text": "h\u00e9llo\n"})
        check("writing in its own directory works", ok, text)
        ok, text = client.call("read_file", {"path": "/home/system/agents/work/note.txt"})
        check("and reads back the same", ok and text == "h\u00e9llo\n", repr(text))
        ok, text = client.call("run_program", {"program": "/system/bin/uname", "arguments": "uname -a"})
        check("a granted program runs", ok and "Emuru" in text, text.replace("\n", " "))
        ok, text = client.call("run_program", {"program": "/system/bin/rm", "arguments": "rm -r /home/system"})
        check("a program that was not granted does not", not ok, text)

        ok, before = client.call("arm_state")
        check("the arm reports its state", ok and "tip" in before)
        ok, text = client.call("arm_reach", {"x": 0.5, "y": 0.1, "z": 0.3, "speed": 0.4})
        check("a move inside the envelope arrives", ok, text.splitlines()[0])
        started = time.time()
        ok, text = client.call("arm_joints", {"yaw": 0.5, "speed": 1})
        ok, text = client.call("arm_joints", {"yaw": -0.5, "speed": 1})
        took = time.time() - started
        check("the kernel holds the speed limit (asked 2.6 rad/s, granted 0.8)", ok and took > 1.3 / 0.8, f"{took:.1f} s")
        ok, text = client.call("arm_joints", {"yaw": 2.0, "speed": 0.5})
        reached = joint(text, "yaw")
        check("the kernel stops the arm at the envelope", not ok and abs(reached - 0.6) < 0.02, f"asked yaw 2.0, got {reached}")
        shot("limited")

        # Take the authority away while the arm is moving.
        client.call("arm_joints", {"yaw": -0.6, "speed": 1})
        holds = vm.serial().count("armd: hold")
        outcome = []

        def move():
            try:
                outcome.append(client.call("arm_joints", {"yaw": 0.6, "speed": 1}))
            except OSError as error:
                outcome.append((False, type(error).__name__))

        vm.type_text("agent revoke cell")
        mover = threading.Thread(target=move, daemon=True)
        mover.start()
        time.sleep(0.7)
        vm.key("ret")
        time.sleep(1.5)
        shot("revoked")
        log = vm.serial()
        ended = re.search(r"agent: cell ended; (\d+) actuator\(s\) told to hold within (\d+) ns", log)
        check("revoking stops the arm it was moving", ended and ended.group(1) == "1",
              f"{int(ended.group(2)) / 1000:.1f} us in the kernel" if ended else "")
        held = re.findall(r"armd: hold, (\d+) us .*? yaw=(-?\d+) mrad moving at (-?\d+)", log)[holds:]
        check("the arm was in mid-move when it was told", bool(held) and abs(int(held[-1][2])) > 200,
              f"{int(held[-1][2]) / 1000} rad/s, heard {held[-1][0]} us later" if held else "")
        mover.join(10)
        check("the agent's move did not finish", not outcome or not outcome[0][0], outcome)
        exited = re.search(r"spawned /system/bin/mcpd as pid=(\d+)", log)
        typed(f"kill -0 {exited.group(1)} && echo ALIVE" if exited else "ps", 0.5)
        shot("after")
        log = vm.serial()
        check("refusals are in the audit log", log.count("ark audit: DENY") >= 5, log.count("ark audit: DENY"))
        check("nothing crashed", "PANIC" not in log and "EXCEPTION" not in log and vm.process.poll() is None)
    finally:
        vm.close()
    print("all checks passed" if not failures else f"{failures} FAILED")
    return failures != 0


if __name__ == "__main__":
    sys.exit(main())
