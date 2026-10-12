#!/usr/bin/env python3
"""Decode Emuru binary trace pages and calculate exact latency distributions."""

from __future__ import annotations

import argparse
import json
import math
import struct
from collections import defaultdict, deque
from pathlib import Path

HEADER = struct.Struct("<HHHHQQII")
RECORD = struct.Struct("<QQHHIQ")

EVENT = {
    "boot_begin": 17, "boot_end": 18,
    "irq_begin": 19, "irq_end": 20,
    "syscall_begin": 21, "syscall_end": 22,
    "switch_begin": 23, "switch_end": 24,
    "command_begin": 25, "command_end": 26,
    "compositor_begin": 27, "compositor_end": 28,
    "gpu_submit": 29, "gpu_fence": 30,
}

PAIR_METRICS = (
    ("boot_phase", "boot_begin", "boot_end"),
    ("interrupt_handler", "irq_begin", "irq_end"),
    ("syscall", "syscall_begin", "syscall_end"),
    ("context_switch", "switch_begin", "switch_end"),
    ("command_completion", "command_begin", "command_end"),
    ("compositor_execution", "compositor_begin", "compositor_end"),
    ("gpu_submission_to_fence", "gpu_submit", "gpu_fence"),
)


def decode(path: Path):
    data = path.read_bytes()
    at = 0
    records = []
    dropped = 0
    while at < len(data):
        if len(data) - at < HEADER.size:
            raise ValueError(f"truncated trace header at byte {at}")
        version, record_size, cpu, reserved, after, next_seq, count, lost = HEADER.unpack_from(data, at)
        if version != 1 or record_size != RECORD.size or reserved:
            raise ValueError(f"invalid trace page at byte {at}")
        at += HEADER.size
        page_bytes = count * record_size
        if len(data) - at < page_bytes:
            raise ValueError(f"truncated trace page for CPU {cpu}")
        for offset in range(at, at + page_bytes, record_size):
            sequence, tsc, event, record_cpu, pad, value = RECORD.unpack_from(data, offset)
            if pad or record_cpu != cpu:
                raise ValueError(f"invalid trace record at byte {offset}")
            records.append({"sequence": sequence, "tsc": tsc, "event": event,
                            "cpu": cpu, "value": value})
        at += page_bytes
        dropped += lost
    records.sort(key=lambda item: (item["tsc"], item["cpu"], item["sequence"]))
    return records, dropped


def nearest_rank(values, percentile):
    if not values:
        return None
    ordered = sorted(values)
    return ordered[max(0, math.ceil(percentile * len(ordered)) - 1)]


def summarize(values, cycles_per_us):
    if not values:
        return {"samples": 0, "p50": None, "p99": None, "p99_9": None, "maximum": None}
    scale = cycles_per_us if cycles_per_us else 1
    return {
        "samples": len(values),
        "p50": nearest_rank(values, .50) / scale,
        "p99": nearest_rank(values, .99) / scale,
        "p99_9": nearest_rank(values, .999) / scale,
        "maximum": max(values) / scale,
    }


def distributions(records, cycles_per_us, external_visible=()):
    samples = defaultdict(list)
    for metric, begin_name, end_name in PAIR_METRICS:
        pending = defaultdict(deque)
        begin, end = EVENT[begin_name], EVENT[end_name]
        for record in records:
            key = (record["cpu"], record["value"])
            if record["event"] == begin:
                pending[key].append(record["tsc"])
            elif record["event"] == end and pending[key]:
                samples[metric].append(record["tsc"] - pending[key].popleft())

    latest_keyboard = None
    wakes = defaultdict(deque)
    for record in records:
        if record["event"] == 10:
            latest_keyboard = record["tsc"]
        elif record["event"] in (14, 31):
            if record["event"] == 31 and latest_keyboard is not None:
                samples["keyboard_irq_to_task_wake"].append(record["tsc"] - latest_keyboard)
                latest_keyboard = None
            wakes[record["value"]].append(record["tsc"])
        elif record["event"] == 15 and wakes[record["value"]]:
            samples["wake_to_scheduled_execution"].append(
                record["tsc"] - wakes[record["value"]].popleft())
        elif record["event"] == 13:
            # Software present completion is not proof that photons changed.
            samples["keyboard_irq_to_present_complete"].append(record["value"])
    samples["keyboard_irq_to_visible_frame"].extend(external_visible)

    required = [
        "interrupt_handler", "keyboard_irq_to_task_wake",
        "wake_to_scheduled_execution", "syscall", "context_switch",
        "command_completion", "compositor_execution", "gpu_submission_to_fence",
        "keyboard_irq_to_present_complete", "keyboard_irq_to_visible_frame", "boot_phase",
    ]
    return {name: summarize(samples[name], cycles_per_us) for name in required}


def markdown(report):
    unit = report["unit"]
    lines = [f"# Emuru latency report\n", f"Dropped records: {report['dropped_records']}\n",
             f"| Metric | Samples | p50 ({unit}) | p99 ({unit}) | p99.9 ({unit}) | max ({unit}) |",
             "|---|---:|---:|---:|---:|---:|"]
    for name, row in report["distributions"].items():
        def show(value): return "—" if value is None else f"{value:.3f}"
        lines.append(f"| {name.replace('_', ' ')} | {row['samples']} | {show(row['p50'])} | "
                     f"{show(row['p99'])} | {show(row['p99_9'])} | {show(row['maximum'])} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("trace", type=Path, help="binary file created by `trace export`")
    parser.add_argument("--cycles-per-us", type=float, default=0,
                        help="TSC cycles per microsecond; omit to report cycles")
    parser.add_argument("--json", type=Path)
    parser.add_argument("--markdown", type=Path)
    parser.add_argument("--visible-samples", type=Path,
                        help="external IRQ-to-photodiode durations, one TSC-cycle value per line")
    parser.add_argument("--allow-dropped", action="store_true",
                        help="permit overwritten trace records (invalid for release claims)")
    parser.add_argument("--minimum-samples", type=int, default=0)
    parser.add_argument("--require", action="append", default=[], metavar="METRIC",
                        help="metric that must meet --minimum-samples; repeat as needed")
    args = parser.parse_args()
    records, dropped = decode(args.trace)
    visible = []
    if args.visible_samples:
        visible = [int(line) for line in args.visible_samples.read_text().splitlines()
                   if line.strip() and not line.lstrip().startswith("#")]
    report = {"schema": 1, "unit": "us" if args.cycles_per_us else "cycles",
              "cycles_per_us": args.cycles_per_us or None, "records": len(records),
              "dropped_records": dropped,
              "distributions": distributions(records, args.cycles_per_us, visible)}
    payload = json.dumps(report, indent=2) + "\n"
    if args.json:
        args.json.write_text(payload)
    else:
        print(payload, end="")
    if args.markdown:
        args.markdown.write_text(markdown(report))
    failures = []
    if dropped and not args.allow_dropped:
        failures.append(f"{dropped} trace records were overwritten")
    for metric in args.require:
        row = report["distributions"].get(metric)
        if row is None:
            failures.append(f"unknown required metric: {metric}")
        elif row["samples"] < args.minimum_samples:
            failures.append(
                f"{metric} has {row['samples']} samples; {args.minimum_samples} required"
            )
    if failures:
        raise SystemExit("invalid benchmark: " + "; ".join(failures))


if __name__ == "__main__":
    main()
