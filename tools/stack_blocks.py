#!/usr/bin/env python3
"""An outside agent stacks the workcell's blocks through Emuru's MCP server.

    tools/stack_blocks.py --port 7700 --token TOKEN

The plan is fixed rather than chosen by a language model, so a run can be
repeated; every call goes through the interface a model would use. The green
block starts near the edge of the grant: with --ask it requests a wider one.
"""
import argparse
import re
import sys

from mcp_client import Client

OPEN_ABOVE = 0.12


def blocks(text):
    return {m[1]: tuple(map(float, m.groups()[1:])) for m in
            re.finditer(r"(\w+) block x=(-?[\d.]+) y=(-?[\d.]+) z=(-?[\d.]+)", text)}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=7700)
    parser.add_argument("--token", required=True)
    parser.add_argument("--speed", type=float, default=0.9)
    parser.add_argument("--ask", help="a grant line to request first")
    parser.add_argument("--reason", default="The green block is outside my range.")
    options = parser.parse_args()
    client = Client(options.port, options.token, 90)
    client.start()

    def do(tool, **arguments):
        worked, text = client.call(tool, arguments)
        shown = " ".join(f"{k}={v}" for k, v in arguments.items())
        print(f"{tool} {shown}\n    {'ok' if worked else 'NO'}  {text.splitlines()[0]}", flush=True)
        return worked, text

    if options.ask:
        do("ask_human", grant=options.ask, reason=options.reason)
    _, text = do("arm_state")
    at = blocks(text)
    size = float(re.search(r"blocks are ([\d.]+)", text)[1])
    x, y, _ = at["blue"]
    for level, name in enumerate(("yellow", "green"), 1):
        bx, by, bz = at[name]
        do("arm_grip", closed=False)
        for step in ((bx, by, bz + OPEN_ABOVE), (bx, by, bz)):
            worked, _ = do("arm_reach", x=step[0], y=step[1], z=round(step[2], 3), speed=options.speed)
            if not worked:
                return 1
        do("arm_grip", closed=True)
        do("arm_reach", x=bx, y=by, z=round(bz + 0.2, 3), speed=options.speed)
        do("arm_reach", x=x, y=y, z=round(bz + 0.2, 3), speed=options.speed)
        do("arm_reach", x=x, y=y, z=round(size * (level + 0.5) + 0.002, 3), speed=options.speed)
        do("arm_grip", closed=False)
        do("arm_reach", x=x, y=y, z=round(size * (level + 0.5) + OPEN_ABOVE, 3), speed=options.speed)
    _, text = client.call("arm_state")
    tops = blocks(text)
    stacked = all(abs(tops[n][0] - x) < 0.02 and abs(tops[n][1] - y) < 0.02 for n in tops) and max(t[2] for t in tops.values()) > size * 2.3
    print("stacked" if stacked else "not stacked", tops)
    return not stacked


if __name__ == "__main__":
    sys.exit(main())
