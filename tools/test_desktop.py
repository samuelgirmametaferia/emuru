#!/usr/bin/env python3
"""Checks what a person at the desktop can do to an agent, with a real mouse.

Refusing a request must leave the agent's grant as it was, allowing it must
widen it, and touching a joint must take the arm from an agent that is moving
it. Needs VirGL. Every line printed is one claim.

    tools/test_desktop.py [--shots DIR]
"""
import argparse
import os
import socket
import threading
import time
import types

import emuru_vm
from mcp_client import Client

TOKEN = "0123456789abcdef0123456789abcdef"
WIDER = ("publish /arm/cmd min=-0.9,-0.6,0,-0.4,-3.1,0 max=0.9,1.6,2.6,2.8,3.1,1 "
         "rate=1.4,1.4,1.6,2,2,4 hz=100 lease=200 mode=clamp")
ALLOW, REFUSE, SHOULDER = (955, 1024), (1087, 1024), (1716, 390)  # on the 1920x1080 screen
failures = 0


def check(claim, holds, detail=""):
    global failures
    failures += not holds
    print(f"{'PASS' if holds else 'FAIL'}  {claim}  {str(detail).splitlines()[0] if detail else ''}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--shots")
    options = parser.parse_args()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    vm = emuru_vm.Vm(types.SimpleNamespace(
        gl=True, headless=True, display="gtk", iommu=False, tcg=False, cpus=4, memory="2G",
        serial=None, nic="virtio", forward=[f"{port}:7700"], script="", keep=False))

    def keys(combo, pause=0.4):
        vm.key(combo)
        time.sleep(pause)

    def typed(line, pause=0.7):
        vm.type_text(line)
        keys("ret", pause)

    def press(at, down=True, up=True):
        vm.move(*at)
        time.sleep(0.2)
        if down:
            vm.button("left", True)
            time.sleep(0.1)
        if up:
            vm.button("left", False)

    def shot(name):
        if options.shots:
            os.makedirs(options.shots, exist_ok=True)
            vm.shot(os.path.join(options.shots, name + ".png"))

    def ask(client, answer):
        said = []
        asking = threading.Thread(target=lambda: said.append(
            client.call("ask_human", {"grant": WIDER, "reason": "A test."})), daemon=True)
        asking.start()
        time.sleep(2)
        shot("asked")
        press(answer)
        asking.join(10)
        return said[0] if said else (None, "no answer came back")

    beyond = {"x": 0.42, "y": 0.3, "z": 0.2, "speed": 0.9}  # yaw 0.62; the grant ends at 0.6
    try:
        assert vm.wait_serial("rice=ledger", 60), "the desktop did not start"
        time.sleep(1.5)
        vm.wait_serial("(DHCP)", 10)
        keys("meta_l-2")
        keys("meta_l-ret", 1.5)
        typed(f"export AGENT_TOKEN={TOKEN}")
        typed("armd &")
        typed("agent start agents/cell.agent &", 1.2)
        keys("meta_l-1")
        keys("meta_l")
        typed("workcell", 3)
        client = Client(port, TOKEN, 30)
        client.start()

        said = ask(client, REFUSE)
        check("a refused request is answered with a no", said[0] is False, said[1])
        said = client.call("arm_reach", beyond)
        check("after a refusal the old limit still holds", said[0] is False, said[1])

        said = ask(client, ALLOW)
        check("an allowed request is answered with a yes", said[0] is True, said[1])
        said = client.call("arm_reach", beyond)
        check("after the allowance the arm goes there", said[0] is True, said[1])

        said = []
        moving = threading.Thread(target=lambda: said.append(
            client.call("arm_reach", {"x": 0.45, "y": -0.25, "z": 0.3, "speed": 0.2})), daemon=True)
        moving.start()
        time.sleep(0.8)
        press(SHOULDER, up=False)
        vm.move(SHOULDER[0] + 30, SHOULDER[1])
        moving.join(10)
        shot("taken")
        check("touching a joint stops the agent's move", bool(said) and said[0][0] is False, said and said[0][1])
        said = client.call("arm_reach", {"x": 0.45, "y": 0.1, "z": 0.3, "speed": 0.4})
        check("the agent cannot take the arm back while it is held", said[0] is False, said[1])
        press(SHOULDER, down=False)
        check("the kernel did not panic", "PANIC" not in vm.serial())
    finally:
        vm.close()
    print("all checks passed" if not failures else f"{failures} failed")
    raise SystemExit(bool(failures))


if __name__ == "__main__":
    main()
