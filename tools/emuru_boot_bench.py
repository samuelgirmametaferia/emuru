#!/usr/bin/env python3
"""Run repeated production TCG boots and report boot-phase distributions."""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import subprocess
from collections import defaultdict
from pathlib import Path

PHASE = {1: "memory", 2: "interrupts", 3: "display_and_drivers", 4: "storage",
         5: "scheduler", 6: "smp", 7: "userspace_handoff"}
PHASE_RE = re.compile(r"boot-phase: id=(\d+) cycles=(\d+)")
CAL_RE = re.compile(r"calibrated cycles_per_us = (\d+)")


def rank(values, fraction):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


def summary(values):
    return {"samples": len(values), "p50": rank(values, .5),
            "p99": rank(values, .99), "p99_9": rank(values, .999),
            "maximum": max(values)}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--runs", type=int, default=20)
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--timeout", type=int, default=20)
    parser.add_argument("--output", type=Path, default=Path("build/bench/tcg-boot"))
    args = parser.parse_args()
    if args.runs < 1 or args.cpus < 1:
        parser.error("runs and CPUs must be positive")

    args.output.mkdir(parents=True, exist_ok=True)
    phase_cycles = defaultdict(list)
    phase_us = defaultdict(list)
    calibrations = []
    for run in range(args.runs):
        environment = os.environ.copy()
        environment.update(EMURU_CPUS=str(args.cpus), EMURU_TIMEOUT=str(args.timeout),
                           EMURU_QEMU_SNAPSHOT="1", EMURU_CPU="max,+apic")
        result = subprocess.run(["./x.sh", "run", "-headless"], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                env=environment)
        log = result.stdout
        (args.output / f"run-{run:04d}.log").write_text(log)
        if result.returncode or "RESULT: PASS (production shell scheduled)" not in log:
            raise SystemExit(f"TCG boot {run} failed; see {args.output / f'run-{run:04d}.log'}")
        calibration = CAL_RE.search(log)
        if not calibration:
            raise SystemExit(f"TCG boot {run} has no TSC calibration")
        cycles_per_us = int(calibration.group(1))
        calibrations.append(cycles_per_us)
        found = {int(item.group(1)): int(item.group(2)) for item in PHASE_RE.finditer(log)}
        if set(found) != set(PHASE):
            raise SystemExit(f"TCG boot {run} has incomplete phase data: {sorted(found)}")
        for phase_id, cycles in found.items():
            name = PHASE[phase_id]
            phase_cycles[name].append(cycles)
            phase_us[name].append(cycles / cycles_per_us)

    report = {
        "schema": 1,
        "target": "qemu-tcg-correctness",
        "performance_comparable": False,
        "runs": args.runs,
        "vcpus": args.cpus,
        "cycles_per_us": summary(calibrations),
        "phase_cycles": {name: summary(values) for name, values in phase_cycles.items()},
        "phase_us": {name: summary(values) for name, values in phase_us.items()},
    }
    destination = args.output / "report.json"
    destination.write_text(json.dumps(report, indent=2) + "\n")
    print(destination)


if __name__ == "__main__":
    main()
