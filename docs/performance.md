# Measuring performance

Emuru performance claims require a raw trace, zero dropped records, at least
100,000 post-warmup samples, and p50, p99, p99.9, and maximum values. Averages
are not acceptance criteria. The binary format is versioned and
exported by a capability-checked Ark trace operation; tracing itself performs
only fixed-size writes to per-CPU rings.

## CPU time per process

Every context switch passes through `process::set_current`, which charges the
TSC cycles since the previous switch on that CPU to the process leaving it (a
lock-free table keyed by process handle, safe inside the switch path).
`emuru_process_info.cpu_us` carries the total; `top` and Task Manager show the
share of one processor since their previous sample.

Measured idle (Lupine, one terminal, 5 s sample, KVM), October 2026:

| | before | after |
|---|---|---|
| desktop | 3.9% | 0.3% |
| terminal | 3.7% | 0.1% |
| sh | 3.6% | 0.6% |
| whole machine | 11.5% | 1.4% |

The fixes: the terminal polls shell output with `app->poll` instead of
redrawing at 20 Hz, and sh's idle polling backs off from 1.5 ms to 16 ms.

## Capture and report

In the shell (the `trace` tool needs the trace-read right, which pid 1 hands down to shells and the shell grants only to `trace`):

```text
trace export /data/latency.bin
```

After transferring that ObjectFS file to the analysis host:

```sh
python3 tools/emuru_trace.py latency.bin \
  --cycles-per-us CALIBRATED_VALUE \
  --visible-samples photodiode-cycles.txt \
  --minimum-samples 100000 \
  --require wake_to_scheduled_execution \
  --json latency.json --markdown latency.md
```

If `--cycles-per-us` is omitted, the report remains in TSC cycles. Percentiles
use the nearest-rank definition. The measured paths are interrupt-handler
entry-to-return, keyboard IRQ-to-wake, wake-to-dispatch, syscall handler
residence, interrupt rescheduling, command completion, compositor execution,
GPU submission-to-fence, and keyboard IRQ-to-software-present-completion. True
keyboard IRQ-to-visible-frame samples come from the timestamped HID injector and
photodiode input supplied with `--visible-samples`; GPU completion is not falsely
called physical visibility. Likewise, interrupt assertion-to-assembly-entry
needs an external GPIO/logic-analyzer edge and is not inferred from the Rust
handler trace.

The analyzer fails closed when any ring reports overwritten records. It also
rejects explicitly required metrics below the requested sample count. Use
`--allow-dropped` only for debugging; such a report is not eligible for an
Emuru performance claim. Long tests must drain incremental syscall pages while
the workload runs, rather than relying on a final 256-record shell snapshot.

For a targeted retained capture, build the benchmark-only image with
`./x.sh trace-build`. It uses eight 262,144-record rings (64 MiB of zero-filled
BSS), enough for more than 100,000 begin/end pairs on one CPU. Ordinary builds
retain 64 compact 256-record rings (512 KiB total). The trace CPU-count query
keeps `trace export` compatible with both layouts.

Boot emits `boot-phase: id=N cycles=N` for memory, interrupts, display/drivers,
storage, scheduler, SMP, and userspace handoff. The same begin/end records are
available in the binary trace.

Repeated TCG correctness boots can be collected with:

```sh
./x.sh boot-bench --runs 20 --cpus 4
```

This writes every raw serial log plus `report.json` below
`build/bench/tcg-boot`. Production builds omit `boot-verbose`; detailed APIC
UART traffic is therefore not included in the timed SMP phase. TCG results are
explicitly marked non-comparable for performance. Each run uses QEMU snapshot
mode, so firmware variables and ObjectFS media start from the same baseline.

## Reference machines

TCG checks correctness and never gives a speed number. KVM is the target for
virtual-machine performance. The first physical candidate is the fanless MSI
MS-C907 with N97, dual Intel 2.5 GbE, RS-485, DIO, optional
CAN, and 9-36 V input. MSI's product page documents those interfaces, while
Intel documents four cores, 3.6 GHz, 12 W, embedded availability, and VT-d.

## Comparing with Linux

No comparison has been run, and nothing in this repository installs or boots Linux. A fair one needs all of this:

- Linux 6.12.96 twice: `PREEMPT_NONE`, and `PREEMPT_RT` with the 6.12.96-rt19 patch. Both with `HZ_1000` and high-resolution timers, and without `HZ_PERIODIC`, `CPU_FREQ` or `CPU_IDLE`.
- The same machine and firmware settings, one isolated measuring CPU, load on all the others.
- An hour or more, at least 100,000 samples, a 250 µs timer interval, real-time priority 80.
- The same graphics commands and resolution, the same timestamped input replay, and the same storage and network load.

OSADL's public QA Farm is useful external context: it continuously stress-tests
many PREEMPT_RT systems with cyclictest and publishes histograms and long-run
maxima. Its combined plot also includes at least one non-RT system and is based
on cyclictest. Those results do **not** use Emuru's hardware or full workload,
so they must never be presented as an identical-workload head-to-head result.
They can contextualize scheduler wakeup latency only. A valid superiority claim
requires the setup above to be run by an independent Linux lab on the same
MS-C907, with the same HID replay, graphics stream, load, firmware settings,
and external visible-frame sensor.

Primary references:

- https://www.kernel.org/pub/linux/kernel/v6.x/
- https://cdn.kernel.org/pub/linux/kernel/projects/rt/6.12/
- https://www.kernel.org/doc/html/v6.10/trace/histogram.html
- https://www.osadl.org/?id=850
- https://www.osadl.org/Combined-latency-plot-of-all-RT-systems.qa-latencyplot-allrt.0.html
- https://ipc.msi.com/product_detail/Industrial-Computer-Box-PC/Embedded-BOX/MS-C907
- https://www.intel.com/content/www/us/en/products/sku/233090/intel-processor-n97-6m-cache-up-to-3-60-ghz/specifications.html
